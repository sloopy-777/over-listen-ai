import asyncio
import math
import os
import struct
import subprocess
from collections import deque
from dataclasses import dataclass

import webrtcvad

RATE = 16_000
FRAME_MS = 30
FRAME_BYTES = RATE * FRAME_MS // 1000 * 2
PREROLL = 10
ONSET = 5
TAIL = 7
EARLY_SILENCE_FRAMES = 25  # 750 ms after the last frame with speech
CHUNK_TARGET = 400
CHUNK_MAX = 500


class AudioError(Exception):
    pass


class AudioMeter:
    def __init__(self, report):
        self.report = report
        self.samples = 0
        self.power = 0
        self.level = 0.0

    def feed(self, frame: bytes) -> None:
        self.samples += len(frame) // 2
        self.power += sum(sample * sample for sample, in struct.iter_unpack("<h", frame))
        if self.samples < RATE * 90 // 1000:
            return

        rms = math.sqrt(self.power / self.samples)
        dbfs = 20 * math.log10(max(1, rms) / 32768)
        level = round(max(0.0, min(1.0, (dbfs + 54) / 44)), 2)
        self.samples = self.power = 0
        if level != self.level:
            self.level = level
            self.report(level)

    def reset(self) -> None:
        self.samples = self.power = 0
        if self.level:
            self.level = 0.0
            self.report(self.level)


def pactl(*args: str) -> str:
    try:
        return subprocess.run(
            ("pactl", *args), capture_output=True, text=True, timeout=3,
            check=True, env={**os.environ, "LC_ALL": "C"},
        ).stdout
    except FileNotFoundError as exc:
        raise AudioError("Instala pulseaudio-utils para acceder a pactl y parec.") from exc
    except subprocess.TimeoutExpired as exc:
        raise AudioError("El servidor de audio no responde.") from exc
    except subprocess.CalledProcessError as exc:
        detail = exc.stderr.strip()
        raise AudioError(f"No se pudo consultar PipeWire o PulseAudio. {detail}") from exc


def monitor_sources() -> tuple[str, list[str]]:
    default = pactl("get-default-sink").strip() + ".monitor"
    sources = [
        row.split()[1] for row in pactl("list", "short", "sources").splitlines()
        if len(row.split()) >= 2 and row.split()[1].endswith(".monitor")
    ]
    return default, sources


def select_monitor(requested: str | None) -> str:
    default, sources = monitor_sources()
    source = requested or default
    if source not in sources:
        raise AudioError(
            f"No se encontró el monitor de salida {source}. Consulta listen-ai sources."
        )
    return source


async def record(source: str, on_frame) -> None:
    try:
        process = await asyncio.create_subprocess_exec(
            "parec", "--verbose", "--raw", "--format=s16le", f"--rate={RATE}", "--channels=1",
            "--latency-msec=60", "--client-name=Listen AI", f"--device={source}",
            "--property=node.dont-move=true", "--property=node.dont-fallback=true",
            "--property=node.dont-reconnect=true",
            stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.PIPE,
            env={**os.environ, "LC_ALL": "C"},
        )
    except FileNotFoundError as exc:
        raise AudioError("Instala pulseaudio-utils para acceder a parec.") from exc

    ready = asyncio.Event()

    async def verify_device() -> None:
        pending = b""
        expected = source.encode()
        while chunk := await process.stderr.read(4096):
            lines = (pending + chunk).replace(b"\r", b"\n").split(b"\n")
            pending = lines.pop()
            for line in lines:
                for prefix in (b"Connected to device ", b"Stream moved to device "):
                    if line.startswith(prefix):
                        device, _, _ = line.removeprefix(prefix).partition(b" ")
                        if device != expected:
                            ready.clear()
                            raise AudioError("El servidor cambió la fuente. Se detuvo la captura.")
                        ready.set()
        ready.clear()
        raise AudioError("Se desconectó el monitor de salida.")

    async def read_frames() -> None:
        await asyncio.wait_for(ready.wait(), 5)
        while True:
            frame = await asyncio.wait_for(process.stdout.readexactly(FRAME_BYTES), 5)
            if ready.is_set():
                on_frame(frame)

    tasks = [asyncio.create_task(verify_device()), asyncio.create_task(read_frames())]
    try:
        done, _ = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in tasks:
            if task in done:
                task.result()
    except asyncio.IncompleteReadError as exc:
        raise AudioError("Se desconectó el monitor de salida.") from exc
    except TimeoutError as exc:
        raise AudioError("El monitor de salida dejó de enviar audio.") from exc
    finally:
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)
        if process.returncode is None:
            try:
                process.terminate()
            except ProcessLookupError:
                pass
        try:
            await asyncio.wait_for(process.communicate(), 2)
        except TimeoutError:
            try:
                process.kill()
            except ProcessLookupError:
                pass
            await process.communicate()


@dataclass(frozen=True)
class SpeechEvent:
    started: bool = False
    audio: bytes = b""
    final: bool = False
    preview: bool = False
    resumed: bool = False


class Segmenter:
    def __init__(self, silence: float, mode: int):
        self.silence_frames = math.ceil(silence * 1000 / FRAME_MS)
        self.mode = mode
        self.reset()

    def reset(self) -> None:
        self.vad = webrtcvad.Vad(self.mode)
        self.preroll: deque[tuple[bytes, bool]] = deque(maxlen=PREROLL)
        self.active = False
        self.frames: list[bytes] = []
        self.quiet = 0
        self.had_speech = False
        self.preview_sent = False
        self.preview_active = False

    def speech_audio(self) -> bytes:
        end = len(self.frames) - self.quiet + TAIL
        return b"".join(self.frames[:end]) if self.had_speech else b""

    def feed(self, frame: bytes) -> SpeechEvent | None:
        voiced = self.vad.is_speech(frame, RATE)
        if not self.active:
            self.preroll.append((frame, voiced))
            if not voiced or sum(is_voice for _, is_voice in self.preroll) < ONSET:
                return None
            self.frames = [data for data, _ in self.preroll]
            self.preroll.clear()
            self.active = self.had_speech = True
            return SpeechEvent(started=True)

        self.frames.append(frame)
        self.had_speech |= voiced
        self.quiet = 0 if voiced else self.quiet + 1
        if self.quiet >= self.silence_frames:
            result = SpeechEvent(audio=self.speech_audio(), final=True)
            self.reset()
            return result

        if voiced and self.preview_active:
            self.preview_active = False
            return SpeechEvent(resumed=True)

        if len(self.frames) >= CHUNK_MAX or (
            len(self.frames) >= CHUNK_TARGET and self.quiet >= TAIL
        ):
            result = SpeechEvent(audio=b"".join(self.frames))
            self.frames.clear()
            self.had_speech = False
            return result
        if (
            self.quiet == EARLY_SILENCE_FRAMES
            and self.had_speech
            and not self.preview_sent
            and len(self.frames) + self.silence_frames - self.quiet < CHUNK_TARGET
        ):
            self.preview_sent = self.preview_active = True
            return SpeechEvent(audio=self.speech_audio(), preview=True)
        return None
