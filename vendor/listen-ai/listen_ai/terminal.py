import re
import sys
from collections import deque
from dataclasses import dataclass
from typing import Literal

CONTROL_CHARS = re.compile(r"[\x00-\x08\x0b-\x1f\x7f-\x9f]")
TEXT_PARTS = re.compile(r"\S+|\s+")
MARKDOWN_PREFIX = re.compile(r"#{1,6}|>|[-+*]|\d{1,9}[.)]|[-*_]{3,}")
EMPHASIS_START = re.compile(r"\*{1,3}(?=[\w`])")
EMPHASIS_END = re.compile(r"\*{1,3}(?=[.,:;!?…)]*$)")


@dataclass(frozen=True)
class SessionStatus:
    state: Literal["listening", "paused", "disconnected"]
    transcribing: bool
    processing: bool


class PlainTextReply:
    def __init__(self):
        self.word = ""
        self.spacing = ""
        self.line_start = True
        self.skip_line = False
        self.fenced = False
        self.inline = False
        self.emphasis = ""
        self.emitted = False

    def feed(self, fragment: str) -> str:
        # Hold only the unfinished word so markup split across chunks can be recognized.
        output = []
        for part in TEXT_PARTS.findall(fragment):
            if not part.isspace():
                self.word += part
                continue
            if self.word:
                word = self.format_word(self.word)
                self.word = ""
                if word:
                    output.append((self.spacing if self.emitted else "") + word)
                    self.spacing = ""
                    self.emitted = True
            if "\n" in part:
                self.spacing = "\n"
                self.line_start = True
                self.skip_line = False
            elif not self.line_start:
                if self.fenced or self.inline:
                    self.spacing += part
                else:
                    self.spacing = " "
        return "".join(output)

    def format_word(self, word: str) -> str:
        if self.skip_line:
            return ""
        if self.line_start:
            if word.startswith(("```", "~~~")):
                self.fenced = not self.fenced
                self.skip_line = True
                self.inline = False
                self.emphasis = ""
                return ""
            if not self.fenced and MARKDOWN_PREFIX.fullmatch(word):
                return ""
            self.line_start = False
        if self.fenced:
            return word
        if not self.inline and not self.emphasis:
            opening = EMPHASIS_START.match(word)
            if opening:
                self.emphasis = opening[0]
                word = word[opening.end():]
        if "`" in word:
            self.inline ^= word.count("`") % 2 == 1
            word = word.replace("`", "")
        if self.emphasis and not self.inline:
            closing = EMPHASIS_END.search(word)
            if closing and closing[0] == self.emphasis:
                word = word[:closing.start()] + word[closing.end():]
                self.emphasis = ""
        return word


class Terminal:
    def __init__(self):
        self.dynamic = sys.stdout.isatty() and sys.stderr.isatty()
        self.state = ""
        self.visible = False
        self.responding = False
        self.reply = PlainTextReply()
        self.notices: deque[str] = deque(maxlen=12)

    def clear(self) -> None:
        if self.visible:
            print("\r\033[2K", end="", file=sys.stderr, flush=True)
            self.visible = False

    def status(self, status: SessionStatus) -> None:
        labels = [{
            "listening": "Escuchando", "paused": "Escucha en pausa",
            "disconnected": "Audio desconectado",
        }[status.state]]
        if status.transcribing:
            labels.append("Transcribiendo")
        if status.processing:
            labels.append("Procesando")
        self.show_status(" · ".join(labels))

    def show_status(self, state: str) -> None:
        changed = self.state != state
        self.state = state
        if self.responding:
            return
        if self.dynamic:
            if not self.visible or changed:
                self.clear()
                print(state, end="", file=sys.stderr, flush=True)
                self.visible = bool(state)
        elif changed and state:
            print(state, file=sys.stderr, flush=True)

    def notice(self, text: str, *, level: str = "warning") -> None:
        text = CONTROL_CHARS.sub("", text)
        if self.responding and self.dynamic:
            self.notices.append(text)
            return
        self.clear()
        print(text, file=sys.stderr, flush=True)
        if self.dynamic:
            self.show_status(self.state)

    def write(self, text: str) -> None:
        self.clear()
        self.responding = True
        fragment = self.reply.feed(text)
        if fragment:
            print(fragment, end="", flush=True)

    def finish_reply(self, *, interrupted: bool = False) -> None:
        if self.responding:
            tail = self.reply.feed("\n")
            if self.reply.emitted:
                print(tail, flush=True)
            self.reply = PlainTextReply()
            self.responding = False
            while self.notices:
                print(self.notices.popleft(), file=sys.stderr, flush=True)

    def close(self) -> None:
        self.finish_reply()
        self.clear()
