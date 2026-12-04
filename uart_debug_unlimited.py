import sys
from datetime import datetime
from pathlib import Path

from PyQt5.QtCore import QIODevice, Qt, QTimer
from PyQt5.QtGui import QFontDatabase, QTextCursor
from PyQt5.QtSerialPort import QSerialPort, QSerialPortInfo
from PyQt5.QtWidgets import (
    QApplication,
    QCheckBox,
    QComboBox,
    QFileDialog,
    QHBoxLayout,
    QLabel,
    QMainWindow,
    QMessageBox,
    QPlainTextEdit,
    QPushButton,
    QVBoxLayout,
    QWidget,
)

# Keep only recent lines in the UI widget so RAM stays low during multi-hour runs.
# Unlimited data is streamed directly to the recording file on disk.
UI_MAX_BLOCKS = 10000
FLUSH_INTERVAL_MS = 2000


class MainWindow(QMainWindow):
    def __init__(self):
        super().__init__()

        self.serial = QSerialPort(self)
        self.rx_bytes = 0

        # Direct-to-disk recording state (no size/line limit).
        self.record_file = None
        self.record_path = None
        self.record_bytes = 0
        self.record_dirty = False

        # Remember the selected UART configuration for automatic reconnect.
        self.saved_port_name = None
        self.saved_baud_rate = None
        self.auto_reconnect_enabled = False

        self.reconnect_timer = QTimer(self)
        self.reconnect_timer.setInterval(1000)
        self.reconnect_timer.timeout.connect(self.try_reconnect)

        self.flush_timer = QTimer(self)
        self.flush_timer.setInterval(FLUSH_INTERVAL_MS)
        self.flush_timer.timeout.connect(self._flush_record_file)

        self.setWindowTitle("UART DEBUG (UNLIMITED LOG)")
        self.resize(1040, 660)
        self.setMinimumSize(760, 420)

        self._build_ui()
        self._connect_signals()
        self.refresh_ports()
        self._set_connected_ui(False)
        self._set_recording_ui(False)

    def _build_ui(self):
        central = QWidget(self)
        self.setCentralWidget(central)

        root_layout = QVBoxLayout(central)
        root_layout.setContentsMargins(12, 12, 12, 12)
        root_layout.setSpacing(8)

        # Top connection bar
        top_bar = QHBoxLayout()
        top_bar.setSpacing(8)

        port_label = QLabel("Port")
        self.port_combo = QComboBox()
        self.port_combo.setMinimumWidth(140)

        baud_label = QLabel("Baud")
        self.baud_combo = QComboBox()
        self.baud_combo.setMinimumWidth(110)

        for baud in (
            1200, 2400, 4800, 9600, 19200, 38400,
            57600, 115200, 230400, 460800, 921600,
        ):
            self.baud_combo.addItem(str(baud), baud)

        default_index = self.baud_combo.findData(115200)
        if default_index >= 0:
            self.baud_combo.setCurrentIndex(default_index)

        self.refresh_button = QPushButton("Refresh")
        self.connect_button = QPushButton("Connect")
        self.record_button = QPushButton("Start Recording")

        top_bar.addWidget(port_label)
        top_bar.addWidget(self.port_combo)
        top_bar.addSpacing(8)
        top_bar.addWidget(baud_label)
        top_bar.addWidget(self.baud_combo)
        top_bar.addWidget(self.refresh_button)
        top_bar.addWidget(self.connect_button)
        top_bar.addSpacing(12)
        top_bar.addWidget(self.record_button)
        top_bar.addStretch(1)

        root_layout.addLayout(top_bar)

        # Receive & recording status header
        rx_header = QHBoxLayout()
        self.rx_title = QLabel(f"UART RX (UI buffer: {UI_MAX_BLOCKS:,} lines)")
        self.rx_title.setStyleSheet("font-weight: 600;")
        self.record_status_label = QLabel("REC: OFF")
        self.rx_count_label = QLabel("RX: 0 B")

        rx_header.addWidget(self.rx_title)
        rx_header.addStretch(1)
        rx_header.addWidget(self.record_status_label)
        rx_header.addSpacing(16)
        rx_header.addWidget(self.rx_count_label)

        root_layout.addLayout(rx_header)

        # Main UART log view
        self.log_view = QPlainTextEdit()
        self.log_view.setReadOnly(True)
        self.log_view.setLineWrapMode(QPlainTextEdit.WidgetWidth)
        self.log_view.document().setMaximumBlockCount(UI_MAX_BLOCKS)

        fixed_font = QFontDatabase.systemFont(QFontDatabase.FixedFont)
        self.log_view.setFont(fixed_font)

        root_layout.addWidget(self.log_view, 1)

        # Bottom bar
        bottom_bar = QHBoxLayout()
        bottom_bar.setSpacing(8)

        self.auto_scroll_checkbox = QCheckBox("Auto scroll")
        self.auto_scroll_checkbox.setChecked(True)

        self.pause_display_checkbox = QCheckBox("Pause display (still records)")
        self.pause_display_checkbox.setChecked(False)

        self.clear_button = QPushButton("Clear")
        self.save_button = QPushButton("Save View")

        self.status_label = QLabel("DISCONNECTED")
        self.status_label.setAlignment(Qt.AlignRight | Qt.AlignVCenter)

        bottom_bar.addWidget(self.auto_scroll_checkbox)
        bottom_bar.addWidget(self.pause_display_checkbox)
        bottom_bar.addWidget(self.clear_button)
        bottom_bar.addWidget(self.save_button)
        bottom_bar.addStretch(1)
        bottom_bar.addWidget(self.status_label)

        root_layout.addLayout(bottom_bar)

        # Keyboard order
        self.setTabOrder(self.port_combo, self.baud_combo)
        self.setTabOrder(self.baud_combo, self.refresh_button)
        self.setTabOrder(self.refresh_button, self.connect_button)
        self.setTabOrder(self.connect_button, self.record_button)
        self.setTabOrder(self.record_button, self.log_view)
        self.setTabOrder(self.log_view, self.auto_scroll_checkbox)
        self.setTabOrder(self.auto_scroll_checkbox, self.pause_display_checkbox)
        self.setTabOrder(self.pause_display_checkbox, self.clear_button)
        self.setTabOrder(self.clear_button, self.save_button)

    def _connect_signals(self):
        self.serial.readyRead.connect(self.on_ready_read)
        self.serial.errorOccurred.connect(self.on_serial_error)

        self.refresh_button.clicked.connect(self.refresh_ports)
        self.connect_button.clicked.connect(self.toggle_connection)
        self.record_button.clicked.connect(self.toggle_recording)
        self.clear_button.clicked.connect(self.clear_log)
        self.save_button.clicked.connect(self.save_view_log)

    def refresh_ports(self):
        selected_name = self.port_combo.currentData()

        self.port_combo.clear()

        ports = QSerialPortInfo.availablePorts()
        for info in ports:
            label = info.portName()

            description = info.description().strip()
            if description:
                label += f" — {description}"

            self.port_combo.addItem(label, info.portName())

        if selected_name:
            for index in range(self.port_combo.count()):
                if self.port_combo.itemData(index) == selected_name:
                    self.port_combo.setCurrentIndex(index)
                    break

    def toggle_connection(self):
        if self.serial.isOpen() or self.auto_reconnect_enabled:
            self.disconnect_serial(manual=True)
        else:
            self.connect_serial()

    def _configure_serial(self, port_name, baud_rate):
        self.serial.setPortName(port_name)
        self.serial.setBaudRate(baud_rate)
        self.serial.setDataBits(QSerialPort.Data8)
        self.serial.setParity(QSerialPort.NoParity)
        self.serial.setStopBits(QSerialPort.OneStop)
        self.serial.setFlowControl(QSerialPort.NoFlowControl)

    def connect_serial(self):
        port_name = self.port_combo.currentData()
        if not port_name:
            QMessageBox.warning(self, "UART", "Không tìm thấy COM port.")
            return

        baud_rate = int(self.baud_combo.currentData())

        self.saved_port_name = port_name
        self.saved_baud_rate = baud_rate
        self.auto_reconnect_enabled = True

        self._configure_serial(port_name, baud_rate)

        if self.serial.open(QIODevice.ReadOnly):
            self.reconnect_timer.stop()
            self._set_connected_ui(True)
            return

        self._set_reconnecting_ui()
        self.reconnect_timer.start()

    def disconnect_serial(self, manual=False):
        if manual:
            self.auto_reconnect_enabled = False
            self.reconnect_timer.stop()

        if self.serial.isOpen():
            self.serial.close()

        if manual:
            self._set_connected_ui(False)
        elif self.auto_reconnect_enabled:
            self._set_reconnecting_ui()
            if not self.reconnect_timer.isActive():
                self.reconnect_timer.start()
        else:
            self._set_connected_ui(False)

    def try_reconnect(self):
        if not self.auto_reconnect_enabled:
            self.reconnect_timer.stop()
            return

        if self.serial.isOpen():
            self.reconnect_timer.stop()
            return

        if not self.saved_port_name or self.saved_baud_rate is None:
            return

        self._configure_serial(self.saved_port_name, self.saved_baud_rate)

        if self.serial.open(QIODevice.ReadOnly):
            self.reconnect_timer.stop()
            self._set_connected_ui(True)
        else:
            self._set_reconnecting_ui()

    def _set_reconnecting_ui(self):
        self.port_combo.setEnabled(False)
        self.baud_combo.setEnabled(False)
        self.refresh_button.setEnabled(False)

        self.connect_button.setText("Disconnect")
        port_name = self.saved_port_name or ""
        self.status_label.setText(f"↻ RECONNECTING   {port_name}")

    def _set_connected_ui(self, connected):
        self.port_combo.setEnabled(not connected)
        self.baud_combo.setEnabled(not connected)
        self.refresh_button.setEnabled(not connected)

        if connected:
            port_name = self.serial.portName()
            baud = self.serial.baudRate()

            self.connect_button.setText("Disconnect")
            self.status_label.setText(f"● CONNECTED   {port_name} @ {baud} 8N1")
        else:
            self.connect_button.setText("Connect")
            self.status_label.setText("○ DISCONNECTED")

    def toggle_recording(self):
        if self.record_file is not None:
            self.stop_recording()
        else:
            self.start_recording()

    def start_recording(self):
        timestamp = datetime.now().strftime("%Y%m%d_%H%M%S")
        default_path = str(Path.home() / f"uart_debug_{timestamp}.log")

        file_name, _ = QFileDialog.getSaveFileName(
            self,
            "Record UART Log to File",
            default_path,
            "Log files (*.log);;Text files (*.txt);;All files (*.*)",
        )
        if not file_name:
            return

        try:
            self.record_file = open(file_name, "w", encoding="utf-8", newline="")
        except OSError as exc:
            self.record_file = None
            QMessageBox.critical(
                self,
                "Record Log",
                f"Không mở được file để ghi.\n\n{exc}",
            )
            return

        self.record_path = Path(file_name)
        self.record_bytes = 0
        self.record_dirty = False
        self.flush_timer.start()
        self._set_recording_ui(True)

    def stop_recording(self):
        self.flush_timer.stop()
        if self.record_file is not None:
            try:
                self.record_file.flush()
                self.record_file.close()
            except OSError:
                pass
            self.record_file = None

        self.record_dirty = False
        self._set_recording_ui(False)

    def _flush_record_file(self):
        if self.record_file is None or not self.record_dirty:
            return
        try:
            self.record_file.flush()
            self.record_dirty = False
        except OSError as exc:
            self.stop_recording()
            QMessageBox.critical(
                self,
                "Record Log",
                f"Lỗi khi flush file log, đã dừng ghi.\n\n{exc}",
            )

    def _set_recording_ui(self, recording):
        if recording and self.record_path is not None:
            self.record_button.setText("Stop Recording")
            self.record_button.setStyleSheet("color: #dc2626; font-weight: 600;")
            self._update_record_status_label()
            self.record_status_label.setStyleSheet("color: #dc2626; font-weight: 600;")
        else:
            self.record_button.setText("Start Recording")
            self.record_button.setStyleSheet("")
            self.record_status_label.setText("REC: OFF")
            self.record_status_label.setStyleSheet("color: #6b7280;")

    def _update_record_status_label(self):
        if self.record_path is None:
            return
        size_str = self._format_bytes(self.record_bytes)
        self.record_status_label.setText(f"● REC: {self.record_path.name} ({size_str})")

    def on_ready_read(self):
        data = bytes(self.serial.readAll())
        if not data:
            return

        self.rx_bytes += len(data)
        self.rx_count_label.setText(f"RX: {self._format_bytes(self.rx_bytes)}")

        text = data.decode("utf-8", errors="replace")

        # Stream directly to disk with no line or size cap.
        if self.record_file is not None:
            try:
                self.record_file.write(text)
                self.record_bytes += len(text.encode("utf-8"))
                self.record_dirty = True
                self._update_record_status_label()
            except OSError as exc:
                self.stop_recording()
                QMessageBox.critical(
                    self,
                    "Record Log",
                    f"Lỗi khi ghi file log (có thể đầy ổ đĩa), đã dừng ghi.\n\n{exc}",
                )

        if self.pause_display_checkbox.isChecked():
            return

        cursor = self.log_view.textCursor()
        cursor.movePosition(QTextCursor.End)
        cursor.insertText(text)

        if self.auto_scroll_checkbox.isChecked():
            self.log_view.setTextCursor(cursor)
            self.log_view.ensureCursorVisible()

    def on_serial_error(self, error):
        if error == QSerialPort.NoError:
            return

        if error == QSerialPort.ResourceError:
            self.disconnect_serial(manual=False)

    def clear_log(self):
        self.log_view.clear()
        self.rx_bytes = 0
        self.rx_count_label.setText("RX: 0 B")

    def save_view_log(self):
        default_path = str(Path.home() / "uart_debug.log")

        file_name, _ = QFileDialog.getSaveFileName(
            self,
            "Save Visible UART Log",
            default_path,
            "Log files (*.log);;Text files (*.txt);;All files (*.*)",
        )

        if not file_name:
            return

        try:
            Path(file_name).write_text(
                self.log_view.toPlainText(),
                encoding="utf-8",
                newline="",
            )
        except OSError as exc:
            QMessageBox.critical(
                self,
                "Save Log",
                f"Không lưu được file.\n\n{exc}",
            )

    @staticmethod
    def _format_bytes(value):
        if value < 1024:
            return f"{value} B"
        if value < 1024 * 1024:
            return f"{value / 1024:.1f} KB"
        if value < 1024 * 1024 * 1024:
            return f"{value / (1024 * 1024):.2f} MB"
        return f"{value / (1024 * 1024 * 1024):.2f} GB"

    def closeEvent(self, event):
        self.auto_reconnect_enabled = False
        self.reconnect_timer.stop()
        self.stop_recording()

        if self.serial.isOpen():
            self.serial.close()

        event.accept()


def main():
    app = QApplication(sys.argv)
    app.setApplicationName("UART Debug Viewer (Unlimited Log)")

    window = MainWindow()
    window.show()

    sys.exit(app.exec_())


if __name__ == "__main__":
    main()
