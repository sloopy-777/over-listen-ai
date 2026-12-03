import argparse
import asyncio
import os
import shlex
import shutil
import sqlite3
import subprocess
import sys
from contextlib import closing
from dataclasses import replace
from pathlib import Path

from . import control
from .audio import AudioError, monitor_sources, select_monitor
from .config import ENV_TEMPLATE, Settings, config_dir, create_private_file, state_db
from .events import JsonLines
from .groq import Groq, GroqError
from .history import History, list_sessions, open_history
from .session import Session
from .terminal import Terminal

APP_ROOT = Path(__file__).resolve().parents[1]


def arguments(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        prog="listen-ai", description="Escucha la salida del PC y muestra respuestas en texto.",
    )
    commands = parser.add_subparsers(dest="command")
    gui = commands.add_parser("gui", help="Abrir la ventana (comando predeterminado).")
    stream = commands.add_parser("stream", help="Emitir eventos JSON para otra aplicación.")
    run = commands.add_parser("run", help="Iniciar una sesión en la terminal.")
    for mode in (gui, stream, run):
        mode.add_argument("--prompt", type=Path, help="Leer el prompt de sistema desde un archivo.")
        mode.add_argument("--source", help="Elegir un monitor de salida de listen-ai sources.")
        mode.add_argument("--silence", type=float, help="Segundos de silencio al finalizar un turno.")
        mode.add_argument("--no-history", action="store_true", help="Usar solo historial en memoria.")
        mode.add_argument("--resume", nargs="?", const="latest", metavar="ID",
                          help="Reanudar una sesión guardada (la última si se omite ID).")
    run.add_argument("--edit-prompt", action="store_true", help="Editar el prompt antes de escuchar.")
    stream.add_argument("--audio-meter", action="store_true", help="Emitir el nivel de audio del monitor.")
    stream.add_argument("--include-history", action="store_true", help="Emitir las respuestas guardadas al iniciar.")
    stream.add_argument("--control-stdin", action="store_true", help="Leer comandos del panel por stdin.")
    doctor = commands.add_parser("doctor", help="Comprobar audio y configuración.")
    doctor.add_argument("--groq", action="store_true", help="Validar la clave y consultar modelos en Groq.")
    commands.add_parser("sources", help="Listar monitores de salida disponibles.")
    commands.add_parser("configure", help="Crear y editar el archivo de variables de entorno.")
    commands.add_parser("sessions", help="Listar las sesiones guardadas.")
    commands.add_parser("cancel", help="Interrumpir y descartar la intervención activa.")
    commands.add_parser("pause", help="Pausar o reanudar la escucha.")
    return parser.parse_args(argv)


def edit(path: Path) -> None:
    editor = shlex.split(os.environ.get("EDITOR") or "nano")
    if not sys.stdin.isatty() or not sys.stdout.isatty():
        raise ValueError("Abre una terminal interactiva para usar el editor.")
    if not editor or shutil.which(editor[0]) is None:
        raise ValueError("Instala nano o configura EDITOR con tu editor de terminal.")
    if subprocess.run([*editor, str(path.resolve())], check=False).returncode:
        raise ValueError("El editor se cerró con un error.")


def system_prompt(options: argparse.Namespace, configured: Path | None = None) -> str:
    explicit = options.prompt or configured
    path = explicit or config_dir() / "prompt.txt"
    if getattr(options, "edit_prompt", False):
        create_private_file(path, "")
        edit(path)
    elif explicit is None and not path.exists():
        path = APP_ROOT / "CONTEXTO_MAESTRO.txt"
    if explicit is not None or path.exists():
        return path.read_text(encoding="utf-8").strip()
    return ""


def require_key(settings: Settings) -> None:
    if not settings.api_key:
        raise ValueError("Falta GROQ_API_KEY. Ejecuta listen-ai configure o expórtala en el entorno.")


async def run_session(source: str, prompt: str, settings: Settings, history: History, ui,
                      *, control_input=None) -> None:
    on_audio = None
    if isinstance(ui, JsonLines):
        ui.saved_answers(history)
        if ui.audio_meter is not None:
            on_audio = ui.audio_meter.feed
    async with Groq.client_for(settings.api_key) as client:
        await Session(
            settings, source, prompt, Groq(settings, client, ui.notice), history, ui, on_audio=on_audio,
        ).run(control_input)


async def check_models(settings: Settings) -> None:
    require_key(settings)
    async with Groq.client_for(settings.api_key) as client:
        models = await Groq(settings, client, lambda _: None).models()
    missing = {settings.stt_model, settings.chat_model} - models
    if missing:
        raise GroqError("Estos modelos no aparecen en Groq: " + ", ".join(sorted(missing)))
    print("Groq confirmó la clave y los modelos configurados.")


def main(argv: list[str] | None = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if not argv or (argv[0].startswith("-") and argv[0] not in ("-h", "--help")):
        argv = ["gui", *argv]
    options = arguments(argv)
    command = options.command
    ui = None
    try:
        if command == "gui":
            launcher = APP_ROOT / "listen-ai"
            window = Path(__file__).with_name("window.py").resolve()
            python = "/usr/bin/python3" if Path("/usr/bin/python3").exists() else shutil.which("python3")
            if not python:
                raise RuntimeError("La ventana necesita Python 3 con PyQt6.")
            os.execv(python, [python, "-IB", str(window), str(launcher), *argv[1:]])
        if command == "stream":
            ui = JsonLines(
                audio_meter=options.audio_meter, include_history=options.include_history,
                control_stdin=options.control_stdin,
            )
        if command in control.COMMANDS:
            print(control.send(command))
            return 0
        if command == "configure":
            path = config_dir() / ".env"
            create_private_file(path, ENV_TEMPLATE)
            edit(path)
            return 0
        if command == "sessions":
            path = state_db()
            if path.exists():
                with closing(open_history(path)) as db:
                    for session_id, started, count in list_sessions(db):
                        print(f"{session_id}\t{started} UTC\t{count} intervenciones")
            return 0
        if command == "sources":
            default, sources = monitor_sources()
            if not sources:
                raise AudioError("El servidor de audio no tiene monitores de salida.")
            for source in sources:
                print(source + (" (predeterminado)" if source == default else ""))
            return 0

        settings = Settings.load()
        if shutil.which("parec") is None:
            raise AudioError("Instala pulseaudio-utils para acceder a parec.")
        if command == "doctor":
            print(f"Monitor de salida: {select_monitor(settings.source)}")
            print(f"Modelos: {settings.stt_model} / {settings.chat_model}")
            if options.groq:
                asyncio.run(check_models(settings))
            else:
                print("GROQ_API_KEY configurada." if settings.api_key else "Falta GROQ_API_KEY.")
                return 0 if settings.api_key else 1
            return 0

        require_key(settings)
        if options.silence is not None:
            if not 0.3 <= options.silence <= 10:
                raise ValueError("--silence debe estar entre 0.3 y 10 segundos.")
            settings = replace(settings, silence=options.silence)
        source = select_monitor(options.source or settings.source)
        prompt = system_prompt(options, settings.prompt_file)
        ui = ui or Terminal()
        control_input = sys.stdin if getattr(options, "control_stdin", False) else None
        if options.no_history or not settings.save_history:
            history = History(None, options.resume, settings.history_turns, settings.context_chars)
            asyncio.run(run_session(source, prompt, settings, history, ui, control_input=control_input))
        else:
            with closing(open_history(state_db())) as db:
                history = History(db, options.resume, settings.history_turns, settings.context_chars)
                asyncio.run(run_session(source, prompt, settings, history, ui, control_input=control_input))
        return 0
    except BrokenPipeError:
        return 0
    except (AudioError, GroqError, OSError, RuntimeError, ValueError, sqlite3.Error) as exc:
        if command == "stream" and ui is not None:
            try:
                ui.emit("error", message=str(exc))
            except BrokenPipeError:
                return 0
        else:
            print(f"listen-ai: {exc}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        return 130
