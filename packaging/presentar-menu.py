import shutil
import sys

from PyQt6.QtCore import QProcess, Qt
from PyQt6.QtWidgets import QApplication, QMenu, QMessageBox, QToolButton


def main(listen_launcher: str) -> int:
    app = QApplication(["over-listen-ai-menu"])
    button = QToolButton()
    button.setWindowTitle("Menú privado")
    button.setWindowFlags(Qt.WindowType.Tool | Qt.WindowType.WindowStaysOnTopHint | Qt.WindowType.FramelessWindowHint)
    button.setText("Menú privado")
    button.setMinimumSize(136, 34)
    button.setPopupMode(QToolButton.ToolButtonPopupMode.InstantPopup)
    menu = QMenu(button)

    def launch(name: str, candidates: tuple[str, ...], arguments: list[str]) -> None:
        for command in candidates:
            executable = shutil.which(command)
            if executable:
                started, _ = QProcess.startDetached(executable, arguments)
                if started:
                    return
        QMessageBox.warning(button, "Over Listen AI", f"No se pudo abrir {name}.")

    menu.addAction("Terminal", lambda: launch("Terminal", ("x-terminal-emulator",), []))
    menu.addAction("Navegador B", lambda: launch("Navegador B", ("firefox", "google-chrome"), ["--new-window", "about:blank"]))
    menu.addAction("Listen AI", lambda: launch("Listen AI", (listen_launcher,), ["gui"]))
    button.setMenu(menu)
    button.adjustSize()
    area = app.primaryScreen().availableGeometry()
    button.move(area.right() - button.width() - 12, area.top() + 12)
    button.show()
    return app.exec()


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1]))
