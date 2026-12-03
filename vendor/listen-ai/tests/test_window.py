import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

try:
    from PyQt6.QtCore import QEventLoop, QTimer
    from PyQt6.QtWidgets import QApplication, QMessageBox
except ImportError:
    QApplication = None


@unittest.skipIf(QApplication is None, "PyQt6 se prueba con el Python del sistema")
class WindowTest(unittest.TestCase):
    def test_sentence_colors_in_stream_and_history(self):
        from listen_ai.window import READING_COLORS, ListenWidget

        os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
        app = QApplication.instance() or QApplication([])
        widget = ListenWidget()

        def ranges(editor):
            block = editor.document().firstBlock()
            colored = []
            while block.isValid():
                encoded = block.text().encode("utf-16-le")
                for entry in block.layout().formats():
                    start = entry.start * 2
                    end = start + entry.length * 2
                    colored.append((
                        encoded[start:end].decode("utf-16-le"),
                        entry.format.foreground().color().name(),
                    ))
                block = block.next()
            return colored

        widget.consume({"type": "reply_start"})
        widget.consume({"type": "reply_delta", "text": "Veo 🌿 al Dr. Ruiz y Ubuntu 24."})
        widget.consume({"type": "reply_delta", "text": "04. Luego reviso logs"})
        app.processEvents()
        self.assertEqual(ranges(widget.answer), [
            ("Veo 🌿 al Dr. Ruiz y Ubuntu 24.04.", READING_COLORS[0]),
            (" Luego reviso logs", READING_COLORS[1]),
        ])
        widget.consume({"type": "reply_delta", "text": ".\n¿Está listo? Sí."})
        widget.consume({"type": "reply_end", "interrupted": False})
        history = widget.history_panel
        history.open_reply(history.entries.item(0))
        app.processEvents()
        self.assertEqual(ranges(history.detail), [
            ("Veo 🌿 al Dr. Ruiz y Ubuntu 24.04.", READING_COLORS[0]),
            (" Luego reviso logs.", READING_COLORS[1]),
            ("¿Está listo?", READING_COLORS[0]),
            (" Sí.", READING_COLORS[1]),
        ])

    def test_child_events_drive_the_panel(self):
        from listen_ai.window import ListenProcess, ListenWidget

        os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
        app = QApplication.instance() or QApplication([])
        widget = ListenWidget()
        worker = ListenProcess(app)
        widget.connect_worker(worker)
        loop = QEventLoop()
        received = []
        statuses = []

        def observe(event):
            received.append(event["type"])
            if event["type"] == "status":
                statuses.append(widget.status_label.text())
            if event["type"] in ("reply_end", "history_cleared", "error"):
                loop.quit()

        worker.event_received.connect(observe)
        events = [
            {"type": "ready", "version": 1, "can_clear_history": True},
            {"type": "history_reply", "text": "Respuesta de una sesión anterior."},
            {"type": "audio_level", "level": 0.6},
            {"type": "status", "state": "listening", "transcribing": True},
            {"type": "status", "state": "listening", "processing": True},
            {"type": "reply_start"},
            {"type": "reply_delta", "text": "Revisaría"},
            {"type": "reply_delta", "text": " el uso de memoria."},
            {"type": "reply_end", "interrupted": False},
        ]
        with tempfile.TemporaryDirectory() as directory:
            launcher = Path(directory) / "engine"
            messages = "".join(json.dumps(event, ensure_ascii=False) + "\n" for event in events)
            launcher.write_text(
                f"#!{sys.executable}\nimport signal\n"
                f"print({messages!r}, end='', flush=True)\n"
                "if input() == 'clear-history':\n"
                "    print('{\"type\": \"history_cleared\"}', flush=True)\n"
                "signal.pause()\n",
                encoding="utf-8",
            )
            launcher.chmod(0o700)
            timer = QTimer()
            timer.setSingleShot(True)
            timer.timeout.connect(loop.quit)
            timer.start(3000)
            try:
                widget.resize(650, 280)
                widget.show()
                self.assertEqual(widget.status_label.text(), "Escuchando")
                self.assertTrue(widget.history_panel.isHidden())
                worker.start(str(launcher))
                loop.exec()
                self.assertEqual(received, [event["type"] for event in events])
                self.assertEqual(statuses, ["Transcribiendo", "Procesando"])
                self.assertEqual(widget.indicator.target, 0.6)
                self.assertEqual(widget.answer.toPlainText(), "Revisaría el uso de memoria.")
                widget.consume({"type": "audio_level", "level": 0})
                widget.consume({"type": "status", "state": "listening"})
                self.assertEqual(widget.indicator.target, 0)
                self.assertEqual(widget.status_label.text(), "Escuchando")
                widget.notice_timer.timeout.emit()
                self.assertEqual(widget.answer.toPlainText(), "Revisaría el uso de memoria.")

                compact_width = widget.width()
                widget.history_toggle.click()
                self.assertFalse(widget.history_panel.isHidden())
                self.assertGreater(widget.width(), compact_width)
                history = widget.history_panel
                self.assertEqual(history.entries.count(), 2)
                history.entries.itemActivated.emit(history.entries.item(1))
                self.assertIs(history.pages.currentWidget(), history.detail)
                self.assertEqual(history.detail.toPlainText(), "Respuesta de una sesión anterior.")
                history.back.click()
                self.assertIs(history.pages.currentWidget(), history.entries)
                widget.splitter.setSizes([230, 380])
                width = widget.splitter.sizes()[0]
                widget.history_toggle.click()
                self.assertTrue(history.isHidden())
                self.assertEqual(widget.width(), compact_width)
                widget.history_toggle.click()
                self.assertAlmostEqual(widget.splitter.sizes()[0], width, delta=4)

                widget.consume({"type": "reply_start"})
                widget.consume({"type": "reply_delta", "text": "Interrumpida."})
                widget.consume({"type": "reply_end", "interrupted": True})
                self.assertEqual(widget.answer.toPlainText(), "Revisaría el uso de memoria.")
                self.assertEqual(history.entries.count(), 2)

                self.assertTrue(history.clear_button.isEnabled())
                with patch.object(QMessageBox, "exec", return_value=QMessageBox.StandardButton.Cancel):
                    history.clear_button.click()
                self.assertEqual(history.entries.count(), 2)
                with patch.object(QMessageBox, "exec", return_value=QMessageBox.StandardButton.Yes):
                    history.clear_button.click()
                self.assertFalse(history.clear_button.isEnabled())
                timer.start(3000)
                loop.exec()
                self.assertEqual(received[-1], "history_cleared")
                self.assertEqual(history.entries.count(), 0)
                self.assertEqual(widget.answer.toPlainText(), "")
            finally:
                worker.stop()
