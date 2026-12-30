# Holter Chest Node Firmware

Firmware cho thiết bị đeo Holter ECG (nRF52840 / Zephyr RTOS).

## Ứng dụng thu & đồng bộ dữ liệu BLE (HolterSync)

Sử dụng ứng dụng **HolterSync** để kết nối BLE, đổi tên thiết bị và tải dữ liệu `.bin` về máy tính:

- **Repository:** https://github.com/kietnq1606/holter-ble-sync

## Ứng dụng tải dữ liệu qua cổng USB (HolterSync USB)

Sử dụng ứng dụng **HolterSync (USB)** để tải dữ liệu `.bin` từ thiết bị Holter về máy tính qua cổng COM/USB:

- **Repository:** https://github.com/kietnq1606/read-ecg-by-com

## Ứng dụng xem & xuất báo cáo ECG (Holter ECG Viewer)

Sử dụng ứng dụng **Holter ECG Viewer** để hiển thị tín hiệu ECG, tư thế, sự kiện từ file `.bin` và xuất báo cáo PDF:

- **Repository:** https://github.com/kietnq1606/ecg_viewer

## Ứng dụng đánh dấu sự kiện bất thường (Holter Event Marker - Android)

Sử dụng ứng dụng **Holter Event Marker** trên Android để kết nối BLE tới thiết bị Holter và nhấn nút đánh dấu thời điểm cảm thấy bất thường:

- **Repository:** https://github.com/kietnq1606/button_app
