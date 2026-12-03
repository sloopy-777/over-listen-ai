import os
import re
from dataclasses import dataclass
from pathlib import Path

ENV_TEMPLATE = """# Guarda este archivo con permisos 600.
GROQ_API_KEY=
# LISTEN_AI_STT_MODEL=whisper-large-v3-turbo
# LISTEN_AI_CHAT_MODEL=openai/gpt-oss-20b
# LISTEN_AI_STT_LANGUAGE=
# LISTEN_AI_STT_PROMPT=
# LISTEN_AI_PROMPT_FILE=
# LISTEN_AI_SOURCE=
# LISTEN_AI_SILENCE=2.4
# LISTEN_AI_VAD_MODE=2
# LISTEN_AI_SAVE_HISTORY=1
# LISTEN_AI_HISTORY_TURNS=8
# LISTEN_AI_CONTEXT_CHARS=5000
"""


def xdg_path(variable: str, fallback: str) -> Path:
    value = Path(os.environ.get(variable, ""))
    path = value if value.is_absolute() else Path.home() / fallback
    return path / "listen-ai"


def config_dir() -> Path:
    return xdg_path("XDG_CONFIG_HOME", ".config")


def state_db() -> Path:
    return xdg_path("XDG_STATE_HOME", ".local/state") / "sessions.sqlite3"


def create_private_file(path: Path, text: str) -> None:
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    except FileExistsError:
        return
    with os.fdopen(fd, "w", encoding="utf-8") as handle:
        handle.write(text)


def load_env() -> dict[str, str]:
    path = config_dir() / ".env"
    values = {}
    if path.exists():
        for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            name, separator, value = line.partition("=")
            name, value = name.strip(), value.strip()
            if not separator or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                raise ValueError(f"Formato inválido en {path}, línea {number}. Usa CLAVE=valor.")
            if len(value) >= 2 and value[0] in ("'", '"') and value[0] == value[-1]:
                value = value[1:-1]
            values[name] = value
    return {**values, **os.environ}


@dataclass(frozen=True)
class Settings:
    api_key: str
    stt_model: str
    chat_model: str
    stt_language: str | None
    source: str | None
    silence: float
    vad_mode: int
    save_history: bool
    history_turns: int
    context_chars: int
    prompt_file: Path | None = None
    stt_prompt: str | None = None

    @classmethod
    def load(cls) -> "Settings":
        env = load_env()

        def number(key, default, cast, low, high):
            try:
                value = cast(env.get(key, default))
                if low <= value <= high:
                    return value
            except ValueError:
                pass
            raise ValueError(f"{key} debe estar entre {low} y {high}.")

        save_history = env.get("LISTEN_AI_SAVE_HISTORY", "1")
        if save_history not in ("0", "1"):
            raise ValueError("LISTEN_AI_SAVE_HISTORY debe ser 0 o 1.")
        language = env.get("LISTEN_AI_STT_LANGUAGE", "").strip()
        if language and not re.fullmatch(r"[a-z]{2}", language):
            raise ValueError("LISTEN_AI_STT_LANGUAGE debe ser un código de dos letras, como es.")
        prompt = env.get("LISTEN_AI_PROMPT_FILE", "").strip()
        return cls(
            api_key=env.get("GROQ_API_KEY", "").strip(),
            stt_model=env.get("LISTEN_AI_STT_MODEL", "").strip() or "whisper-large-v3-turbo",
            chat_model=env.get("LISTEN_AI_CHAT_MODEL", "").strip() or "openai/gpt-oss-20b",
            stt_language=language or None,
            stt_prompt=env.get("LISTEN_AI_STT_PROMPT", "").strip() or None,
            source=env.get("LISTEN_AI_SOURCE", "").strip() or None,
            silence=number("LISTEN_AI_SILENCE", 2.4, float, 0.3, 10),
            vad_mode=number("LISTEN_AI_VAD_MODE", 2, int, 0, 3),
            save_history=save_history == "1",
            history_turns=number("LISTEN_AI_HISTORY_TURNS", 8, int, 0, 30),
            context_chars=number("LISTEN_AI_CONTEXT_CHARS", 5000, int, 500, 30_000),
            prompt_file=config_dir() / Path(prompt).expanduser() if prompt else None,
        )
