import asyncio
import signal
import sqlite3
from dataclasses import dataclass

from . import control
from .audio import AudioError, Segmenter, SpeechEvent, record
from .config import Settings
from .groq import Groq, GroqError
from .history import History
from .terminal import CONTROL_CHARS, SessionStatus

MAX_BACKLOG = 32
MAX_SPOKEN_CHARS = 5000
IGNORE = "[[OMITIR]]"
CONTEXT = "[[CONTEXTO]]"
RESPONSE_RULES = f"""Escuchas intervenciones de una conversación en tiempo real.
Responde en español, usando otros idiomas solo para términos técnicos o nombres.
Da una respuesta breve y directa a las preguntas o intervenciones que ameriten una respuesta.
Si las palabras son un comentario pertinente para recordar pero no requieren respuesta, escribe
únicamente {CONTEXT}. Si son ruido, fragmentos sin sentido o una conversación ajena a tu
misión que no aporta contexto, escribe únicamente {IGNORE}. Nunca incluyas esas marcas
en una respuesta normal. La transcripción puede contener errores.
Presenta la respuesta en texto plano y con espaciado compacto para leerla en voz alta."""


@dataclass(eq=False)
class Turn:
    spoken: str = ""
    discarded: bool = False
    preview_audio: bytes | None = None
    preview_text: str | None = None


class Session:
    def __init__(self, settings: Settings, source: str, prompt: str, groq: Groq,
                 history: History, ui, *, on_audio=None):
        self.source = source
        self.prompt = prompt + "\n\n" + RESPONSE_RULES if prompt else RESPONSE_RULES
        self.groq = groq
        self.history = history
        self.ui = ui
        self.on_audio = on_audio
        self.segmenter = Segmenter(settings.silence, settings.vad_mode)
        self.audio_jobs: asyncio.Queue = asyncio.Queue(maxsize=MAX_BACKLOG)
        self.reply_jobs: asyncio.Queue = asyncio.Queue(maxsize=MAX_BACKLOG)
        self.pending: dict[Turn, None] = {}
        self.current: Turn | None = None
        self.transcribing: tuple[Turn, asyncio.Task, bool] | None = None
        self.replying: tuple[Turn, asyncio.Task] | None = None
        self.capture: asyncio.Task | None = None
        self.listening = asyncio.Event()
        self.listening.set()
        self.reconnecting = False
        self.backlog_reported = False

    def refresh(self) -> None:
        if not self.listening.is_set():
            state = "paused"
        elif self.reconnecting:
            state = "disconnected"
        else:
            state = "listening"
        self.ui.status(SessionStatus(
            state, self.transcribing is not None, self.replying is not None,
        ))

    def discard(self, turn: Turn) -> None:
        turn.discarded = True
        self.pending.pop(turn, None)
        if self.current is turn:
            self.current = None
            self.segmenter.reset()
        for active in (self.replying, self.transcribing):
            if active is not None and active[0] is turn and not active[1].done():
                active[1].cancel()

    def clear_history(self) -> None:
        try:
            self.history.clear()
        except sqlite3.Error:
            self.ui.history_clear_failed("No se pudo guardar el borrado del historial.")
            return
        for turn in tuple(self.pending):
            self.discard(turn)
        self.segmenter.reset()
        self.ui.history_cleared()

    def command(self, name: str) -> str:
        if name == "pause":
            if self.listening.is_set():
                self.listening.clear()
                if self.capture is not None and not self.capture.cancelling():
                    self.capture.cancel()
                if self.current is not None:
                    self.discard(self.current)
                else:
                    self.segmenter.reset()
                result = "Escucha en pausa."
            else:
                self.listening.set()
                result = "Escucha reanudada."
            self.refresh()
            return result

        turn = next(iter(self.pending), None)
        if self.replying is not None and not self.replying[1].done():
            turn = self.replying[0]
        if turn is None:
            return "Sin intervenciones pendientes."
        self.discard(turn)
        result = "Intervención descartada."
        self.ui.notice("Interrumpido. " + result, level="interruption")
        return result

    def ingest(self, frame: bytes) -> None:
        if not self.listening.is_set():
            return
        if self.reconnecting:
            self.reconnecting = False
            self.refresh()
        if self.on_audio is not None:
            self.on_audio(frame)

        event = self.segmenter.feed(frame)
        if event is None:
            return
        if event.started:
            if len(self.pending) >= MAX_BACKLOG:
                self.segmenter.reset()
                if not self.backlog_reported:
                    self.ui.notice("Cola de audio llena. Se descartaron intervenciones.")
                    self.backlog_reported = True
                return
            self.backlog_reported = False
            self.current = Turn()
            self.pending[self.current] = None
            return
        turn = self.current
        if turn is None:
            return
        if event.resumed:
            turn.preview_audio = turn.preview_text = None
            active = self.transcribing
            if active is not None and active[0] is turn and active[2]:
                active[1].cancel()
            return
        if event.preview:
            if self.transcribing is not None or not self.audio_jobs.empty():
                return
            turn.preview_audio = event.audio
        if event.final:
            self.current = None
        try:
            self.audio_jobs.put_nowait((turn, event))
        except asyncio.QueueFull:
            self.discard(turn)
            self.ui.notice("Cola de audio llena. Se descartó una intervención.")

    async def capture_loop(self) -> None:
        while True:
            await self.listening.wait()
            self.capture = asyncio.create_task(record(self.source, self.ingest))
            try:
                await asyncio.shield(self.capture)
            except asyncio.CancelledError:
                if asyncio.current_task().cancelling():
                    if not self.capture.cancelling():
                        self.capture.cancel()
                    await asyncio.gather(self.capture, return_exceptions=True)
                    raise
            except AudioError as exc:
                if self.current is not None:
                    self.discard(self.current)
                else:
                    self.segmenter.reset()
                if not self.reconnecting:
                    self.reconnecting = True
                    self.refresh()
                    self.ui.notice(f"{exc} Reintentando la captura.")
                await asyncio.sleep(2)
            finally:
                self.capture = None

    async def transcribe_audio(self, turn: Turn, event: SpeechEvent) -> str | None:
        job = asyncio.create_task(self.groq.transcribe(event.audio))
        self.transcribing = (turn, job, event.preview)
        self.refresh()
        try:
            return await job
        except asyncio.CancelledError:
            invalidated = event.preview and turn.preview_audio is None
            if asyncio.current_task().cancelling() or not (turn.discarded or invalidated):
                raise
        except GroqError as exc:
            if not event.preview:
                self.discard(turn)
                self.ui.notice(f"Transcripción: {exc}")
        finally:
            self.transcribing = None
            self.refresh()
        return None

    async def transcribe_loop(self) -> None:
        while True:
            turn, event = await self.audio_jobs.get()
            if turn.discarded:
                continue
            if event.audio:
                if event.preview:
                    if turn.preview_audio is not None:
                        turn.preview_text = await self.transcribe_audio(turn, event)
                    continue
                if turn.preview_audio == event.audio and turn.preview_text is not None:
                    text = turn.preview_text
                else:
                    text = await self.transcribe_audio(turn, event)
                turn.preview_audio = turn.preview_text = None
                if text and not turn.discarded:
                    turn.spoken = (turn.spoken + " " + text).strip()[-MAX_SPOKEN_CHARS:]

            if event.final and not turn.discarded:
                if any(char.isalnum() for char in turn.spoken):
                    try:
                        self.reply_jobs.put_nowait(turn)
                    except asyncio.QueueFull:
                        self.discard(turn)
                        self.ui.notice("Cola de respuestas llena. Se descartó una intervención.")
                else:
                    self.pending.pop(turn, None)

    async def respond(self, turn: Turn) -> None:
        messages = [
            {"role": "system", "content": self.prompt},
            *self.history.messages(),
            {"role": "user", "content": turn.spoken},
        ]
        fragments = []
        prefix = ""
        decision = None
        interrupted = False
        try:
            async for fragment in self.groq.stream_reply(messages):
                fragment = CONTROL_CHARS.sub("", fragment)
                if decision in (IGNORE, CONTEXT):
                    continue
                if decision is None:
                    prefix = (prefix + fragment).lstrip()
                    if not prefix:
                        continue
                    for marker in (IGNORE, CONTEXT):
                        if prefix.startswith(marker):
                            decision = marker
                            break
                    if decision is not None:
                        continue
                    if any(marker.startswith(prefix) for marker in (IGNORE, CONTEXT)):
                        continue
                    fragment = prefix
                    decision = "reply"
                fragments.append(fragment)
                self.ui.write(fragment)

            if decision == CONTEXT:
                self.history.remember(turn.spoken, None)
            elif fragments:
                self.history.remember(turn.spoken, "".join(fragments).strip())
        except asyncio.CancelledError:
            interrupted = True
            raise
        except GroqError as exc:
            interrupted = True
            self.ui.notice(f"Respuesta: {exc}")
        except sqlite3.Error as exc:
            self.ui.notice(f"No se pudo guardar el historial local. {exc}")
        finally:
            self.pending.pop(turn, None)
            self.ui.finish_reply(interrupted=interrupted)

    async def reply_loop(self) -> None:
        while True:
            turn = await self.reply_jobs.get()
            if turn.discarded:
                continue
            job = asyncio.create_task(self.respond(turn))
            self.replying = (turn, job)
            self.refresh()
            try:
                await job
            except asyncio.CancelledError:
                if not turn.discarded or asyncio.current_task().cancelling():
                    raise
            finally:
                self.replying = None
                self.refresh()

    async def run(self, control_input=None) -> None:
        server = await control.serve(self.command)
        stop = asyncio.Event()
        loop = asyncio.get_running_loop()
        for sig in (signal.SIGINT, signal.SIGTERM):
            loop.add_signal_handler(sig, stop.set)
        self.ui.notice(f"Salida de audio: {self.source}", level="info")
        self.refresh()
        tasks = [
            asyncio.create_task(worker()) for worker in (
                self.capture_loop, self.transcribe_loop, self.reply_loop, stop.wait,
            )
        ]
        if control_input is not None:
            tasks.append(asyncio.create_task(control.read_stdin(control_input, self.clear_history)))
        try:
            async with server:
                done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
                for task in done:
                    task.result()
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
            for sig in (signal.SIGINT, signal.SIGTERM):
                loop.remove_signal_handler(sig)
            self.ui.close()
