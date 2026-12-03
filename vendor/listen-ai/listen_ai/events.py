import json
from dataclasses import asdict

from .audio import AudioMeter
from .terminal import CONTROL_CHARS, PlainTextReply, SessionStatus


class JsonLines:
    def __init__(
        self, *, audio_meter: bool = False, include_history: bool = False, control_stdin: bool = False,
    ):
        self.reply = PlainTextReply()
        self.previous_status = None
        self.audio_meter = AudioMeter(lambda level: self.emit("audio_level", level=level)) if audio_meter else None
        self.include_history = include_history
        self.emit("ready", version=1, **({"can_clear_history": True} if control_stdin else {}))

    @staticmethod
    def emit(event: str, **data) -> None:
        print(json.dumps({"type": event, **data}, ensure_ascii=False), flush=True)

    def status(self, status: SessionStatus) -> None:
        if self.previous_status != status:
            self.previous_status = status
            self.emit("status", **asdict(status))
            if self.audio_meter is not None and status.state != "listening":
                self.audio_meter.reset()

    def saved_answers(self, history) -> None:
        if self.include_history:
            for answer in history.saved_answers():
                text = PlainTextReply().feed(CONTROL_CHARS.sub("", answer) + "\n")
                if text:
                    self.emit("history_reply", text=text)

    def history_cleared(self) -> None:
        self.emit("history_cleared")

    def history_clear_failed(self, message: str) -> None:
        self.emit("history_clear_failed", message=message)

    def notice(self, text: str, *, level: str = "warning") -> None:
        self.emit("notice", message=CONTROL_CHARS.sub("", text), level=level)

    def write(self, text: str) -> None:
        started = self.reply.emitted
        fragment = self.reply.feed(text)
        if fragment:
            if not started:
                self.emit("reply_start")
            self.emit("reply_delta", text=fragment)

    def finish_reply(self, *, interrupted: bool = False) -> None:
        if not interrupted:
            self.write("\n")
        if self.reply.emitted:
            self.emit("reply_end", interrupted=interrupted)
        self.reply = PlainTextReply()

    def close(self) -> None:
        self.finish_reply(interrupted=True)
