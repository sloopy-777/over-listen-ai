import json
import math
import re
import signal
import sys

try:
    from PyQt6.QtCore import QObject, QProcess, QRectF, QTimer, Qt, pyqtSignal
    from PyQt6.QtGui import QColor, QIcon, QPainter, QSyntaxHighlighter, QTextCursor
    from PyQt6.QtWidgets import (
        QApplication, QHBoxLayout, QLabel, QListWidget, QListWidgetItem, QMessageBox, QPlainTextEdit,
        QSplitter, QStackedLayout, QToolButton, QVBoxLayout, QWidget,
    )
except ImportError as exc:
    if __name__ != "__main__":
        raise
    raise SystemExit("La ventana necesita PyQt6. En Debian o Mint instala python3-pyqt6.") from exc


STYLE = """
QWidget#listenSurface {
    background: #171e29;
}
QLabel#listenStatus, QLabel#historyTitle {
    color: #e1e9f2;
    font-size: 14px;
    font-weight: 600;
}
QToolButton {
    color: #d7e0ec;
    background: #222d3d;
    border: 1px solid #334258;
    border-radius: 6px;
    padding: 4px 8px;
}
QToolButton:hover, QToolButton:checked {
    background: #303f55;
    color: white;
}
QToolButton#historyBack {
    font-size: 18px;
    padding: 0 8px;
}
QToolButton#historyDelete {
    color: #ffb1af;
}
QToolButton#historyDelete:disabled {
    color: #8390a3;
}
QWidget#historyPane {
    background: #1c2533;
    border-radius: 8px;
}
QListWidget, QPlainTextEdit {
    background: transparent;
    color: #eef3f9;
    border: none;
    selection-background-color: #345a79;
    selection-color: white;
}
QListWidget {
    font-size: 13px;
    outline: none;
}
QListWidget::item {
    padding: 7px 5px;
    border-radius: 4px;
}
QListWidget::item:hover {
    background: #2a374a;
}
QPlainTextEdit#listenAnswer {
    background: #171e29;
    font-size: 19px;
}
QPlainTextEdit#historyAnswer {
    background: #1c2533;
    font-size: 15px;
}
QLabel#historyEmpty {
    color: #abb9cd;
    font-size: 13px;
}
QSplitter::handle:horizontal {
    background: #344258;
    border: 3px solid #171e29;
    border-radius: 4px;
}
QScrollBar:vertical {
    background: transparent;
    width: 7px;
    margin: 2px 0;
}
QScrollBar::handle:vertical {
    background: #48586c;
    border-radius: 3px;
    min-height: 18px;
}
QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {
    height: 0;
}
QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {
    background: transparent;
}
"""

STATES = {
    "listening": ("Escuchando", "#77e7ca"),
    "transcribing": ("Transcribiendo", "#83d8f5"),
    "processing": ("Procesando", "#b6a5fa"),
    "paused": ("En pausa", "#efbd77"),
    "disconnected": ("Audio desconectado", "#f0a28f"),
}

READING_COLORS = ("#f2f5fa", "#aae8d8")
SENTENCE_END = re.compile(r"""([.!?…]+)[»”"'’\)\]]*(?=\s|$)""")
ABBREVIATION = re.compile(
    r"\b(?:sr|sra|srta|dr|dra|ing|lic|ud|uds|pág|aprox|núm|ej|[a-záéíóúüñ])$",
    re.IGNORECASE,
)


class SentenceHighlighter(QSyntaxHighlighter):
    def __init__(self, document):
        super().__init__(document)
        self.colors = tuple(QColor(color) for color in READING_COLORS)

    def highlightBlock(self, text: str) -> None:
        color = int(self.previousBlockState() == 1)
        start = offset = 0
        for ending in SENTENCE_END.finditer(text):
            if ending[1] == "." and ABBREVIATION.search(text, 0, ending.start()):
                continue
            end = ending.end()
            # Qt document ranges count UTF-16 units, including pairs used by emoji.
            length = len(text[start:end].encode("utf-16-le")) // 2
            self.setFormat(offset, length, self.colors[color])
            start = end
            offset += length
            color ^= 1
        if start < len(text):
            self.setFormat(offset, len(text[start:].encode("utf-16-le")) // 2, self.colors[color])
        self.setCurrentBlockState(color)


class AudioIndicator(QWidget):
    def __init__(self, parent=None):
        super().__init__(parent)
        self.setFixedSize(36, 24)
        self.color = QColor(STATES["listening"][1])
        self.level = self.target = self.phase = 0.0
        self.animation = QTimer(self)
        self.animation.setInterval(32)
        self.animation.timeout.connect(self.advance)

    def set_color(self, color: str) -> None:
        self.color = QColor(color)
        self.update()

    def set_level(self, level: float) -> None:
        self.target = max(0.0, min(1.0, level))
        if not self.animation.isActive() and (self.target or self.level):
            self.animation.start()

    def advance(self) -> None:
        self.level += (self.target - self.level) * (0.42 if self.target > self.level else 0.23)
        self.phase = (self.phase + 0.34) % math.tau
        if not self.target and self.level < 0.008:
            self.level = 0.0
            self.animation.stop()
        self.update()

    def paintEvent(self, event) -> None:
        painter = QPainter(self)
        painter.setRenderHint(QPainter.RenderHint.Antialiasing)
        painter.setPen(Qt.PenStyle.NoPen)
        for index, weight in enumerate((0.50, 0.78, 1.0, 0.76, 0.52)):
            wave = 0.70 + 0.30 * math.sin(self.phase + index * 0.85)
            height = 4 + 19 * weight * wave * self.level
            ink = QColor(self.color)
            ink.setAlphaF(0.55 + 0.44 * weight)
            painter.setBrush(ink)
            painter.drawRoundedRect(QRectF(3 + index * 7, (24 - height) / 2, 3.5, height), 1.75, 1.75)


def reading_area(name: str) -> QPlainTextEdit:
    area = QPlainTextEdit()
    area.setObjectName(name)
    area.setReadOnly(True)
    area.setUndoRedoEnabled(False)
    area.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
    area.document().setDocumentMargin(5)
    area.sentence_highlighter = SentenceHighlighter(area.document())
    return area


class HistoryPanel(QWidget):
    clear_requested = pyqtSignal()

    def __init__(self):
        super().__init__()
        self.setObjectName("historyPane")
        self.setAttribute(Qt.WidgetAttribute.WA_StyledBackground)
        self.setMinimumWidth(164)
        self.back = QToolButton()
        self.back.setObjectName("historyBack")
        self.back.setText("←")
        self.back.setAccessibleName("Volver a la lista")
        self.back.setToolTip("Volver a la lista")
        self.back.clicked.connect(self.show_list)

        title = QLabel("Historial")
        title.setObjectName("historyTitle")
        header = QHBoxLayout()
        header.addWidget(self.back)
        header.addWidget(title, 1)

        self.entries = QListWidget()
        self.entries.setAccessibleName("Respuestas guardadas")
        self.entries.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
        self.entries.setTextElideMode(Qt.TextElideMode.ElideRight)
        self.entries.itemClicked.connect(self.open_reply)
        self.entries.itemActivated.connect(self.open_reply)
        self.detail = reading_area("historyAnswer")
        self.detail.setAccessibleName("Respuesta guardada")
        self.empty = QLabel("Aún no hay respuestas")
        self.empty.setObjectName("historyEmpty")
        self.empty.setWordWrap(True)
        self.empty.setAlignment(Qt.AlignmentFlag.AlignCenter)
        self.can_clear = False
        self.clearing = False
        self.clear_button = QToolButton()
        self.clear_button.setText("Borrar historial")
        self.clear_button.setObjectName("historyDelete")
        self.clear_button.clicked.connect(self.confirm_clear)

        self.pages = QStackedLayout()
        for page in (self.entries, self.detail, self.empty):
            self.pages.addWidget(page)
        layout = QVBoxLayout(self)
        layout.setContentsMargins(9, 9, 9, 9)
        layout.addLayout(header)
        layout.addLayout(self.pages)
        layout.addWidget(self.clear_button, alignment=Qt.AlignmentFlag.AlignLeft)
        self.show_list()
        self.update_clear_button()

    def add_reply(self, text: str) -> None:
        preview = " ".join(text.split())
        item = QListWidgetItem(preview[:88] + ("…" if len(preview) > 88 else ""))
        item.setData(Qt.ItemDataRole.UserRole, text)
        self.entries.insertItem(0, item)
        self.update_clear_button()
        if self.pages.currentWidget() is self.empty:
            self.show_list()

    def open_reply(self, item: QListWidgetItem) -> None:
        self.detail.setPlainText(item.data(Qt.ItemDataRole.UserRole))
        self.back.show()
        self.pages.setCurrentWidget(self.detail)

    def show_list(self) -> None:
        self.back.hide()
        self.pages.setCurrentWidget(self.entries if self.entries.count() else self.empty)

    def update_clear_button(self) -> None:
        self.clear_button.setEnabled(self.can_clear and not self.clearing and self.entries.count() > 0)

    def confirm_clear(self) -> None:
        dialog = QMessageBox(self)
        dialog.setWindowTitle("Borrar historial")
        dialog.setText("¿Borrar todas las respuestas de este historial?")
        dialog.setInformativeText("Se reiniciará el contexto de la sesión y se descartará la respuesta en curso.")
        dialog.setStandardButtons(QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.Cancel)
        dialog.setDefaultButton(QMessageBox.StandardButton.Cancel)
        dialog.button(QMessageBox.StandardButton.Yes).setText("Borrar")
        if dialog.exec() == QMessageBox.StandardButton.Yes:
            self.clearing = True
            self.update_clear_button()
            self.clear_requested.emit()

    def clear(self) -> None:
        self.entries.clear()
        self.detail.clear()
        self.clearing = False
        self.show_list()
        self.update_clear_button()


class ListenWidget(QWidget):
    """A Qt surface that consumes the events from `listen-ai stream`."""

    def __init__(self, parent=None):
        super().__init__(parent)
        self.setObjectName("listenSurface")
        self.setAttribute(Qt.WidgetAttribute.WA_StyledBackground)
        self.setStyleSheet(STYLE)
        self.state = "listening"
        self.activity = "listening"
        self.last_reply = ""
        self.history_width = 184
        self.history_expansion = 0
        self.history_offset = 0
        self.notice_timer = QTimer(self)
        self.notice_timer.setSingleShot(True)
        self.notice_timer.timeout.connect(self.show_activity)

        self.history_panel = HistoryPanel()
        self.answer = reading_area("listenAnswer")
        self.answer.setAccessibleName("Respuesta")
        self.indicator = AudioIndicator()
        self.status_label = QLabel()
        self.status_label.setObjectName("listenStatus")
        self.status_label.setTextFormat(Qt.TextFormat.PlainText)
        self.status_label.setWordWrap(True)

        self.history_toggle = QToolButton()
        self.history_toggle.setText("Historial")
        self.history_toggle.setCheckable(True)
        self.history_toggle.setToolTip("Mostrar historial")
        self.history_toggle.toggled.connect(self.set_history_visible)
        header = QHBoxLayout()
        header.setSpacing(8)
        header.addWidget(self.history_toggle)
        header.addStretch()
        header.addWidget(self.indicator, alignment=Qt.AlignmentFlag.AlignVCenter)
        header.addWidget(self.status_label, alignment=Qt.AlignmentFlag.AlignVCenter)

        main = QWidget()
        main.setMinimumWidth(255)
        layout = QVBoxLayout(main)
        layout.setContentsMargins(1, 1, 1, 0)
        layout.setSpacing(10)
        layout.addLayout(header)
        layout.addWidget(self.answer, 1)

        self.splitter = QSplitter(Qt.Orientation.Horizontal)
        self.splitter.setChildrenCollapsible(False)
        self.splitter.setHandleWidth(8)
        self.splitter.addWidget(self.history_panel)
        self.splitter.addWidget(main)
        self.splitter.setStretchFactor(1, 1)
        self.history_panel.hide()

        surface = QVBoxLayout(self)
        surface.setContentsMargins(14, 12, 14, 12)
        surface.addWidget(self.splitter)
        self.show_activity()

    def connect_worker(self, worker) -> None:
        worker.event_received.connect(self.consume)
        self.history_panel.clear_requested.connect(worker.clear_history)

    def set_history_visible(self, visible: bool) -> None:
        can_resize = self.isWindow() and not (self.isMaximized() or self.isFullScreen())
        if visible:
            if can_resize and self.screen() is not None:
                bounds = self.screen().availableGeometry()
                self.history_expansion = min(
                    self.history_width + self.splitter.handleWidth(),
                    max(0, bounds.width() - self.frameGeometry().width()),
                )
                self.resize(self.width() + self.history_expansion, self.height())
                left = max(bounds.left(), self.x() - self.history_expansion)
                self.history_offset = self.x() - left
                self.move(left, self.y())
            self.history_panel.show()
            self.splitter.setSizes([self.history_width, max(0, self.splitter.width() - self.history_width)])
        else:
            self.history_width = self.splitter.sizes()[0] or self.history_width
            self.history_panel.hide()
            self.layout().activate()
            if can_resize and self.history_expansion:
                self.resize(self.width() - self.history_expansion, self.height())
                self.move(self.x() + self.history_offset, self.y())
            self.history_expansion = self.history_offset = 0
        self.history_toggle.setToolTip("Ocultar historial" if visible else "Mostrar historial")

    def show_status(self, message: str, color: str) -> None:
        self.indicator.set_color(color)
        self.status_label.setText(message)

    def show_activity(self) -> None:
        self.show_status(*STATES[self.activity])

    def consume(self, event: dict) -> None:
        kind = event.get("type")
        if kind == "ready":
            self.history_panel.can_clear = bool(event.get("can_clear_history"))
            self.history_panel.update_clear_button()
        elif kind == "status" and event.get("state") in ("listening", "paused", "disconnected"):
            self.state = event["state"]
            self.activity = self.state
            if self.state != "listening":
                self.indicator.set_level(0)
            elif event.get("processing"):
                self.activity = "processing"
            elif event.get("transcribing"):
                self.activity = "transcribing"
            self.notice_timer.stop()
            self.show_activity()
        elif kind == "audio_level" and self.state == "listening":
            self.indicator.set_level(event["level"])
        elif kind == "history_reply":
            self.history_panel.add_reply(event["text"])
        elif kind == "history_cleared":
            self.history_panel.clear()
            self.last_reply = ""
            self.answer.clear()
        elif kind == "history_clear_failed":
            self.history_panel.clearing = False
            self.history_panel.update_clear_button()
            self.show_status(event["message"], "#efbd77")
            self.notice_timer.start(7000)
        elif kind == "reply_start":
            self.answer.clear()
        elif kind == "reply_delta":
            cursor = QTextCursor(self.answer.document())
            cursor.movePosition(QTextCursor.MoveOperation.End)
            cursor.insertText(event["text"])
        elif kind == "reply_end":
            if event.get("interrupted"):
                self.answer.setPlainText(self.last_reply)
            else:
                self.last_reply = self.answer.toPlainText()
                if self.last_reply.strip():
                    self.history_panel.add_reply(self.last_reply)
        elif kind == "error":
            self.history_panel.can_clear = False
            self.history_panel.clearing = False
            self.history_panel.update_clear_button()
            self.notice_timer.stop()
            self.indicator.set_level(0)
            self.show_status(event["message"], "#f0a28f")
        elif kind == "notice" and event.get("level") == "warning":
            self.show_status(event["message"], "#efbd77")
            self.notice_timer.start(7000)


class ListenProcess(QObject):
    """Run the engine without blocking Qt and forward its events to any widget."""

    event_received = pyqtSignal(dict)

    def __init__(self, parent=None):
        super().__init__(parent)
        self.process = QProcess(self)
        self.process.setProcessChannelMode(QProcess.ProcessChannelMode.ForwardedErrorChannel)
        self.process.readyReadStandardOutput.connect(self.read_events)
        self.process.errorOccurred.connect(self.process_error)
        self.process.finished.connect(self.process_finished)
        self.pending = b""
        self.closing = False
        self.reported_error = False

    def start(self, executable: str, arguments=()) -> None:
        if self.process.state() != QProcess.ProcessState.NotRunning:
            return
        self.pending = b""
        self.closing = self.reported_error = False
        self.process.start(executable, ["stream", "--audio-meter", "--include-history", "--control-stdin", *arguments])

    def clear_history(self) -> None:
        if self.process.state() != QProcess.ProcessState.Running or self.process.write(b"clear-history\n") < 0:
            self.event_received.emit({
                "type": "history_clear_failed",
                "message": "No se pudo contactar con el motor.",
            })

    def read_events(self) -> None:
        lines = (self.pending + bytes(self.process.readAllStandardOutput())).split(b"\n")
        self.pending = lines.pop()
        for line in lines:
            try:
                event = json.loads(line)
            except ValueError:
                continue
            if isinstance(event, dict):
                if event.get("type") == "error":
                    self.reported_error = True
                self.event_received.emit(event)

    def process_error(self, error: QProcess.ProcessError) -> None:
        if error == QProcess.ProcessError.FailedToStart and not self.closing:
            self.reported_error = True
            self.event_received.emit({"type": "error", "message": "No se pudo iniciar Listen AI."})

    def process_finished(self) -> None:
        self.read_events()
        if not self.closing and not self.reported_error:
            self.event_received.emit({"type": "error", "message": "La sesión de Listen AI terminó."})

    def stop(self) -> None:
        self.closing = True
        if self.process.state() != QProcess.ProcessState.NotRunning:
            self.process.terminate()
            if not self.process.waitForFinished(3_500):
                self.process.kill()
                self.process.waitForFinished(1_000)


def main(executable: str, arguments: list[str]) -> int:
    app = QApplication(["listen-ai"])
    app.setApplicationName("listen-ai")
    app.setDesktopFileName("listen-ai")
    widget = ListenWidget()
    widget.setWindowTitle("Listen AI")
    widget.setWindowIcon(QIcon.fromTheme("audio-speakers"))
    widget.setMinimumSize(285, 145)
    widget.resize(440, 224)

    worker = ListenProcess(app)
    widget.connect_worker(worker)
    app.aboutToQuit.connect(worker.stop)

    heartbeat = QTimer(app)
    heartbeat.timeout.connect(lambda: None)
    heartbeat.start(250)
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: app.quit())

    widget.show()
    worker.start(executable, arguments)
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1], sys.argv[2:]))
