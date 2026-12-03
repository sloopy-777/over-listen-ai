import os
import sqlite3
import uuid
from collections import deque
from pathlib import Path

SCHEMA = """
CREATE TABLE IF NOT EXISTS sessions (
    id TEXT PRIMARY KEY,
    started TEXT DEFAULT CURRENT_TIMESTAMP
);
CREATE TABLE IF NOT EXISTS turns (
    id INTEGER PRIMARY KEY,
    session TEXT NOT NULL REFERENCES sessions(id),
    spoken TEXT NOT NULL,
    answer TEXT
);
CREATE INDEX IF NOT EXISTS turns_by_session ON turns(session, id);
"""


def open_history(path: Path) -> sqlite3.Connection:
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT, 0o600)
    os.close(fd)
    db = sqlite3.connect(path)
    try:
        db.executescript(SCHEMA)
    except sqlite3.Error:
        db.close()
        raise
    return db


def list_sessions(db: sqlite3.Connection):
    return db.execute(
        """SELECT id, started,
           (SELECT count(*) FROM turns WHERE session = sessions.id)
           FROM sessions ORDER BY rowid DESC"""
    )


class History:
    def __init__(self, db, resume: str | None, max_turns: int, max_chars: int):
        self.db = db
        self.session = uuid.uuid4().hex[:12]
        self.recent: deque[tuple[str, str | None]] = deque(maxlen=max_turns)
        self.max_chars = max_chars
        if resume is not None:
            if db is None:
                raise ValueError("Activa el historial para reanudar una sesión.")
            if resume == "latest":
                row = db.execute("SELECT id FROM sessions ORDER BY rowid DESC LIMIT 1").fetchone()
            else:
                row = db.execute("SELECT id FROM sessions WHERE id = ?", (resume,)).fetchone()
            if row is None:
                raise ValueError("No se encontró la sesión. Consulta listen-ai sessions.")
            self.session = row[0]
            turns = db.execute(
                "SELECT spoken, answer FROM turns WHERE session = ? ORDER BY id DESC LIMIT ?",
                (self.session, max_turns),
            ).fetchall()
            self.recent.extend(reversed(turns))

    def remember(self, spoken: str, answer: str | None) -> None:
        self.recent.append((spoken, answer))
        if self.db is not None:
            with self.db:
                self.db.execute("INSERT OR IGNORE INTO sessions(id) VALUES (?)", (self.session,))
                self.db.execute(
                    "INSERT INTO turns(session, spoken, answer) VALUES (?, ?, ?)",
                    (self.session, spoken, answer),
                )

    def saved_answers(self):
        if self.db is not None:
            for (answer,) in self.db.execute(
                "SELECT answer FROM turns WHERE answer IS NOT NULL AND answer != '' ORDER BY id"
            ):
                yield answer

    def clear(self) -> None:
        if self.db is not None:
            with self.db:
                self.db.execute("DELETE FROM turns")
                self.db.execute("DELETE FROM sessions")
        self.recent.clear()
        self.session = uuid.uuid4().hex[:12]

    def messages(self) -> list[dict[str, str]]:
        selected = []
        remaining = self.max_chars
        for spoken, answer in reversed(self.recent):
            size = len(spoken) + len(answer or "")
            if size > remaining:
                break
            selected.append((spoken, answer))
            remaining -= size

        messages = []
        for spoken, answer in reversed(selected):
            messages.append({"role": "user", "content": spoken})
            if answer:
                messages.append({"role": "assistant", "content": answer})
        return messages
