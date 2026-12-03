import asyncio
import io
import json
import struct
import tempfile
import unittest
import uuid
from contextlib import closing, redirect_stdout
from dataclasses import replace
from pathlib import Path
from unittest.mock import Mock, patch

import httpx

from listen_ai import control
from listen_ai.audio import CHUNK_MAX, EARLY_SILENCE_FRAMES, FRAME_BYTES, Segmenter
from listen_ai.cli import arguments, main, system_prompt
from listen_ai.config import Settings
from listen_ai.events import JsonLines
from listen_ai.groq import Groq, GroqError
from listen_ai.history import History, list_sessions, open_history
from listen_ai.session import Session
from listen_ai.terminal import SessionStatus, Terminal


def settings():
    return Settings("test", "whisper-large-v3-turbo", "openai/gpt-oss-20b",
                    None, None, 2.4, 2, True, 8, 5000)


class PromptTest(unittest.TestCase):
    def test_default_master_and_single_run_override(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            config = root / "config"
            config.mkdir()
            (root / "CONTEXTO_MAESTRO.txt").write_text("maestro", encoding="utf-8")
            other = root / "otro prompt.txt"
            other.write_text("alternativo", encoding="utf-8")
            with patch("listen_ai.cli.APP_ROOT", root), patch("listen_ai.cli.config_dir", return_value=config):
                self.assertEqual(system_prompt(arguments(["gui"])), "maestro")
                self.assertEqual(system_prompt(arguments(["stream", "--prompt", str(other)])), "alternativo")
                self.assertEqual(system_prompt(arguments(["gui"])), "maestro")

    def test_default_window_forwards_prompt_argument(self):
        with patch("listen_ai.cli.os.execv", side_effect=SystemExit) as execute:
            with self.assertRaises(SystemExit):
                main(["--prompt", "otro prompt.txt"])
        self.assertEqual(execute.call_args.args[1][-2:], ["--prompt", "otro prompt.txt"])


class TestVad:
    def __init__(self, mode):
        pass

    def is_speech(self, frame, rate):
        return frame == b"v"


class SegmentationTest(unittest.TestCase):
    def test_short_noise_and_silence_generate_no_turn(self):
        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            detector = Segmenter(2.4, 2)
            for frame in [b"s"] * 30 + [b"v"] * 4 + [b"s"] * 120:
                self.assertIsNone(detector.feed(frame))

    def test_emits_audio_during_long_speech_and_ends_after_silence(self):
        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            detector = Segmenter(2.4, 2)
            events = [event for _ in range(CHUNK_MAX + 15)
                      if (event := detector.feed(b"v")) is not None]
            self.assertTrue(events[0].started)
            self.assertEqual(events[1].audio, b"v" * CHUNK_MAX)
            self.assertFalse(events[1].final)
            early = [event for _ in range(79) if (event := detector.feed(b"s")) is not None]
            self.assertEqual(len(early), 1)
            self.assertTrue(early[0].preview)
            self.assertFalse(early[0].final)
            final = detector.feed(b"s")
            self.assertTrue(final.final)
            self.assertEqual(final.audio, b"v" * 15 + b"s" * 7)
            self.assertEqual(final.audio, early[0].audio)
            self.assertIsNone(detector.feed(b"s"))

    def test_short_silence_threshold_goes_directly_to_a_final_chunk(self):
        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            detector = Segmenter(0.3, 2)
            for _ in range(10):
                detector.feed(b"v")
            events = [event for _ in range(10) if (event := detector.feed(b"s")) is not None]
            self.assertEqual(len(events), 1)
            self.assertTrue(events[0].final)
            self.assertFalse(events[0].preview)


class HistoryTest(unittest.TestCase):
    def test_clear_removes_persisted_sessions_and_in_memory_context(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "sessions.sqlite3"
            with closing(open_history(path)) as db:
                old = History(db, None, 4, 5000)
                old.remember("pregunta antigua", "respuesta antigua")
                active = History(db, None, 4, 5000)
                active.remember("pregunta reciente", "respuesta reciente")
                previous_id = active.session
                active.clear()
                self.assertEqual(active.messages(), [])
                self.assertNotEqual(active.session, previous_id)
                active.remember("pregunta nueva", "respuesta nueva")
            with closing(open_history(path)) as db:
                self.assertEqual(len(list(list_sessions(db))), 1)
                saved = History(db, None, 4, 5000)
                self.assertEqual(list(saved.saved_answers()), ["respuesta nueva"])

    def test_resume_with_budget_and_keep_context_only(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "sessions.sqlite3"
            with closing(open_history(path)) as db:
                history = History(db, None, 4, 50)
                history.remember("a" * 60, "respuesta antigua")
                history.remember("un dato", None)
                history.remember("pregunta", "respuesta")
                self.assertEqual(list(list_sessions(db))[0][2], 3)
            with closing(open_history(path)) as db:
                resumed = History(db, "latest", 4, 50)
                self.assertEqual(resumed.session, history.session)
                self.assertEqual(resumed.messages(), [
                    {"role": "user", "content": "un dato"},
                    {"role": "user", "content": "pregunta"},
                    {"role": "assistant", "content": "respuesta"},
                ])


class GroqTest(unittest.IsolatedAsyncioTestCase):
    async def test_wav_payload_filtered_transcription_and_event_stream(self):
        async def handle(request):
            if request.url.path.endswith("/audio/transcriptions"):
                body = await request.aread()
                self.assertIn(b"RIFF", body)
                self.assertIn(b"whisper-large-v3-turbo", body)
                self.assertIn(b'name="prompt"', body)
                self.assertIn(b"Entrevista de monitoreo. SLA, NOC, VPN.", body)
                return httpx.Response(200, json={"segments": [
                    {"text": " ruido", "avg_logprob": -1.2, "no_speech_prob": 0.85},
                    {"text": " pregunta real", "avg_logprob": -0.1, "no_speech_prob": 0.03},
                ]})
            self.assertTrue(json.loads(request.content)["stream"])
            return httpx.Response(200, text=(
                'data: {"choices":[{"delta":{"reasoning":"interno"}}]}\n\n'
                'data: {"choices":[{"delta":{"content":"Hola"}}]}\n\n'
                'data: {"choices":[{"delta":{"content":" mundo"}}]}\n\n'
                'data: [DONE]\n\n'
            ))

        async with httpx.AsyncClient(
            base_url="https://fake.groq/openai/v1/", transport=httpx.MockTransport(handle),
        ) as client:
            config = replace(settings(), stt_prompt="Entrevista de monitoreo. SLA, NOC, VPN.")
            groq = Groq(config, client, lambda _: None)
            self.assertEqual(await groq.transcribe(bytes(FRAME_BYTES)), "pregunta real")
            self.assertEqual([chunk async for chunk in groq.stream_reply([])], ["Hola", " mundo"])

    async def test_rate_limit_retry_and_truncated_response(self):
        requests = []

        def handle(request):
            requests.append(request.url.path)
            if len(requests) == 1:
                return httpx.Response(429, headers={"Retry-After": "1"})
            return httpx.Response(200, text='data: {"choices":[{"delta":{"content":"Hola"}}]}\n\n')

        notices = []
        async with httpx.AsyncClient(
            base_url="https://fake.groq/", transport=httpx.MockTransport(handle),
        ) as client:
            groq = Groq(settings(), client, notices.append)
            stream = groq.stream_reply([])
            self.assertEqual(await anext(stream), "Hola")
            with self.assertRaisesRegex(GroqError, "antes de completarse"):
                await anext(stream)
        self.assertEqual(len(requests), 2)
        self.assertEqual(len(notices), 1)


class TerminalTest(unittest.TestCase):
    def test_markdown_split_across_chunks_is_printed_as_compact_text(self):
        response = (
            "Primero    confirmo el impacto.\n\n"
            "1. **Visión general**\n\n"
            "```bash\n    free -h\n```\n\n"
            "## Interpretación\n"
            "*Disponible* es la referencia."
        )
        output = io.StringIO()
        with redirect_stdout(output):
            terminal = Terminal()
            for char in response:
                terminal.write(char)
            self.assertTrue(output.getvalue().startswith("Primero confirmo el impacto."))
            self.assertTrue(output.getvalue().endswith("es la"))
            terminal.finish_reply()
        self.assertEqual(output.getvalue(), (
            "Primero confirmo el impacto.\n"
            "Visión general\n"
            "free -h\n"
            "Interpretación\n"
            "Disponible es la referencia.\n"
        ))

    def test_terminal_preserves_inline_command_syntax_and_resets_for_next_reply(self):
        output = io.StringIO()
        with redirect_stdout(output):
            terminal = Terminal()
            terminal.write("Usaría `ps -eo pid,%mem | grep -E 'a  b|c'`.")
            terminal.finish_reply()
            terminal.write("Después revisaría los procesos con CPU alta.")
            terminal.finish_reply()
        self.assertEqual(output.getvalue(), (
            "Usaría ps -eo pid,%mem | grep -E 'a  b|c'.\n"
            "Después revisaría los procesos con CPU alta.\n"
        ))


class JsonLinesTest(unittest.TestCase):
    def test_status_and_reply_are_emitted_as_individual_events(self):
        output = io.StringIO()
        with redirect_stdout(output):
            stream = JsonLines()
            state = SessionStatus("listening", False, False)
            stream.status(state)
            stream.status(state)
            stream.write("**Primero** revisaría")
            self.assertIn('"text": "Primero"', output.getvalue())
            stream.finish_reply()
        events = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertEqual(events, [
            {"type": "ready", "version": 1},
            {"type": "status", "state": "listening", "transcribing": False, "processing": False},
            {"type": "reply_start"},
            {"type": "reply_delta", "text": "Primero"},
            {"type": "reply_delta", "text": " revisaría"},
            {"type": "reply_end", "interrupted": False},
        ])

    def test_cancel_discards_the_unprinted_tail(self):
        output = io.StringIO()
        with redirect_stdout(output):
            stream = JsonLines()
            stream.write("Respuesta parcial")
            stream.finish_reply(interrupted=True)
        events = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertEqual(events[-2:], [
            {"type": "reply_delta", "text": "Respuesta"},
            {"type": "reply_end", "interrupted": True},
        ])

    def test_meter_uses_pcm_and_returns_to_silence(self):
        output = io.StringIO()
        with redirect_stdout(output):
            stream = JsonLines(audio_meter=True)
            self.assertIsNotNone(stream.audio_meter)
            for amplitude in (0, 180, 2900, 0):
                frame = struct.pack("<h", amplitude) * (FRAME_BYTES // 2)
                for _ in range(3):
                    stream.audio_meter.feed(frame)
        events = [json.loads(line) for line in output.getvalue().splitlines()]
        levels = [event["level"] for event in events if event["type"] == "audio_level"]
        self.assertEqual(len(levels), 3)
        self.assertTrue(0 < levels[0] < levels[1] <= 1)
        self.assertEqual(levels[2], 0)

    def test_saved_replies_are_loaded_without_altering_context(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "sessions.sqlite3"
            with closing(open_history(path)) as db:
                first = History(db, None, 4, 5000)
                first.remember("contexto", None)
                first.remember("primera pregunta", "**Primera respuesta.**")
                second = History(db, None, 4, 5000)
                second.remember("segunda pregunta", "Respuesta nueva.")
            with closing(open_history(path)) as db, redirect_stdout(io.StringIO()) as output:
                new = History(db, None, 4, 5000)
                JsonLines(include_history=True).saved_answers(new)
                self.assertEqual(new.messages(), [])
        self.assertEqual([json.loads(line) for line in output.getvalue().splitlines()][1:], [
            {"type": "history_reply", "text": "Primera respuesta."},
            {"type": "history_reply", "text": "Respuesta nueva."},
        ])


class SessionTest(unittest.IsolatedAsyncioTestCase):
    async def test_preview_is_reused_and_comment_waits_for_the_turn_boundary(self):
        transcribed = asyncio.Event()
        classified = asyncio.Event()
        calls = []
        prompts = []

        class Client:
            async def transcribe(self, pcm):
                calls.append(pcm)
                transcribed.set()
                return "El incidente ocurrió en el nodo secundario."

            async def stream_reply(self, messages):
                prompts.append(messages[-1]["content"])
                yield "[[CONTEXTO]]"
                classified.set()

        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            history = History(None, None, 8, 5000)
            ui = Mock()
            session = Session(settings(), "test.monitor", "", Client(), history, ui)
            tasks = [
                asyncio.create_task(session.transcribe_loop()), asyncio.create_task(session.reply_loop()),
            ]
            try:
                async with asyncio.timeout(2):
                    for frame in [b"v"] * 12 + [b"s"] * EARLY_SILENCE_FRAMES:
                        session.ingest(frame)
                    await transcribed.wait()
                    self.assertFalse(classified.is_set())
                    self.assertEqual(list(history.recent), [])
                    for _ in range(80 - EARLY_SILENCE_FRAMES):
                        session.ingest(b"s")
                    await classified.wait()
                self.assertEqual(calls, [b"v" * 12 + b"s" * 7])
                self.assertEqual(prompts, ["El incidente ocurrió en el nodo secundario."])
                self.assertEqual(list(history.recent), [("El incidente ocurrió en el nodo secundario.", None)])
                ui.write.assert_not_called()
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)

    async def test_resumed_speech_invalidates_the_preview_without_splitting_the_question(self):
        began = asyncio.Event()
        cancelled = asyncio.Event()
        answered = asyncio.Event()
        calls = []
        prompts = []

        class Client:
            async def transcribe(self, pcm):
                calls.append(pcm)
                if len(calls) == 1:
                    began.set()
                    try:
                        await asyncio.Future()
                    except asyncio.CancelledError:
                        cancelled.set()
                        raise
                return "¿Qué revisas primero cuando falla PostgreSQL?"

            async def stream_reply(self, messages):
                prompts.append(messages[-1]["content"])
                yield "Revisaría el error de conexión."
                answered.set()

        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            history = History(None, None, 8, 5000)
            session = Session(settings(), "test.monitor", "", Client(), history, Mock())
            tasks = [
                asyncio.create_task(session.transcribe_loop()), asyncio.create_task(session.reply_loop()),
            ]
            try:
                async with asyncio.timeout(2):
                    for frame in [b"v"] * 12 + [b"s"] * EARLY_SILENCE_FRAMES:
                        session.ingest(frame)
                    await began.wait()
                    for _ in range(9):
                        session.ingest(b"v")
                    await cancelled.wait()
                    self.assertFalse(answered.is_set())
                    for _ in range(80):
                        session.ingest(b"s")
                    await answered.wait()
                self.assertEqual(calls, [
                    b"v" * 12 + b"s" * 7,
                    b"v" * 12 + b"s" * EARLY_SILENCE_FRAMES + b"v" * 9 + b"s" * 7,
                ])
                self.assertEqual(prompts, ["¿Qué revisas primero cuando falla PostgreSQL?"])
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)

    async def test_cancel_keeps_subsequent_audio_and_drops_interrupted_turn(self):
        began = asyncio.Event()
        next_transcribed = asyncio.Event()
        next_answered = asyncio.Event()
        texts = iter(["intervención equivocada", "intervención correcta"])
        requests = []
        output = []

        class Client:
            async def transcribe(self, pcm):
                text = next(texts)
                if text == "intervención correcta":
                    next_transcribed.set()
                return text

            async def stream_reply(self, messages):
                requests.append(messages)
                if len(requests) == 1:
                    yield "Respuesta parcial"
                    began.set()
                    await asyncio.Future()
                else:
                    yield "Respuesta correcta"
                    next_answered.set()

        class UI:
            status = notice = lambda self, text, **kwargs: None

            def write(self, text):
                output.append(text)

            def finish_reply(self, *, interrupted=False):
                pass

        with patch("listen_ai.audio.webrtcvad.Vad", TestVad):
            history = History(None, None, 8, 5000)
            session = Session(settings(), "test.monitor", "Contexto de prueba", Client(), history, UI())
            tasks = [asyncio.create_task(session.transcribe_loop()), asyncio.create_task(session.reply_loop())]
            try:
                async with asyncio.timeout(3):
                    for frame in [b"v"] * 10 + [b"s"] * 80:
                        session.ingest(frame)
                    await began.wait()
                    for frame in [b"v"] * 10 + [b"s"] * 80:
                        session.ingest(frame)
                    await next_transcribed.wait()
                    self.assertEqual(session.command("cancel"), "Intervención descartada.")
                    await next_answered.wait()
                self.assertEqual(output, ["Respuesta parcial", "Respuesta correcta"])
                self.assertEqual(len(requests[1]), 2)
                self.assertIn("Contexto de prueba", requests[1][0]["content"])
                self.assertEqual(list(history.recent), [
                    ("intervención correcta", "Respuesta correcta"),
                ])
            finally:
                for task in tasks:
                    task.cancel()
                await asyncio.gather(*tasks, return_exceptions=True)

    async def test_control_accepts_commands_from_another_process_entry_point(self):
        with patch.object(control, "ADDRESS", f"\0listen-ai-test-{uuid.uuid4().hex}"):
            server = await control.serve(lambda command: f"received {command}")
            async with server:
                self.assertEqual(await asyncio.to_thread(control.send, "pause"), "received pause")
                self.assertEqual(await asyncio.to_thread(control.send, "cancel"), "received cancel")
