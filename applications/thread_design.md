# Thiết kế Luồng & Máy Trạng Thái (FSM) — Chest Node

Tài liệu mô tả tổng quan sự phối hợp giữa các thành phần chạy đồng thời, sơ đồ FSM và bảng hành động của từng trạng thái trong firmware `chest_node`.

---

## 1. Tổng quan Phối hợp Hệ thống

```mermaid
flowchart LR
    ACQ["Acquisition Thread (Ưu tiên 4)"] -- "Buffer đầy" --> STG["Storage Thread (Ưu tiên 6)"]
    STG -- "Buffer trống" --> ACQ
    STG <-- "Khóa Flash" --> FLASH[("SPI NAND Flash")]
    BLE["BLE Thread (Ưu tiên 5)"] <-- "Khóa Flash" --> FLASH
    BLE <--> APP["HolterSync App (BLE)"]
    BAT["Battery Monitor (System Workqueue)"] -. "Đọc pin định kỳ" .-> LED["LED báo pin"]
```

| Thành phần | Ưu tiên / Ngữ cảnh | Vai trò chính |
| :--- | :---: | :--- |
| **Acquisition** | 4 (Cao nhất) | Thu mẫu ECG 500 Hz và IMU, đóng gói liên tục vào bộ đệm đôi rồi chuyển sang Storage. |
| **BLE** | 5 (Trung bình) | Nhận lệnh từ App, đọc dữ liệu từ Flash, gửi từng khung kèm xác nhận ACK/NACK và xóa Flash sau khi hoàn tất. |
| **Storage** | 6 (Thấp nhất) | Nhận bộ đệm đầy từ Acquisition, ghi từng trang xuống Flash và trả bộ đệm trống về lại. |
| **Battery Monitor** | System Workqueue | Gọi `saadc_acq_read_bat()` đọc mức pin định kỳ, gọi `debug_led_on()` / `debug_led_off()` để sáng tĩnh khi pin ổn hoặc nháy khi pin yếu, và gọi `k_work_reschedule()` để tự hẹn lịch chu kỳ kế tiếp. |

---

## 2. Acquisition Thread (`acq_thread`)

```mermaid
stateDiagram-v2
    [*] --> ACQ_IDLE

    ACQ_IDLE --> ACQ_WAIT_BUFFER : Bắt đầu chu kỳ

    ACQ_WAIT_BUFFER --> ACQ_WAIT_SAMPLE : Đã có buffer trống
    ACQ_WAIT_BUFFER --> ACQ_WAIT_BUFFER : Chưa lấy được buffer

    ACQ_WAIT_SAMPLE --> ACQ_READ_SAMPLE : Đủ khối mẫu ECG mới
    ACQ_WAIT_SAMPLE --> ACQ_WAIT_SAMPLE : Chờ mẫu hoặc lỗi DMA

    ACQ_READ_SAMPLE --> ACQ_SUBMIT : Buffer đã đầy
    ACQ_READ_SAMPLE --> ACQ_WAIT_SAMPLE : Buffer chưa đầy

    ACQ_SUBMIT --> ACQ_DONE : Gửi sang Storage thành công
    ACQ_SUBMIT --> ACQ_SUBMIT : Hàng đợi đang đầy (thử lại)

    ACQ_DONE --> ACQ_IDLE : Hoàn tất chu kỳ
```

| State | Hành động (Action) | Chuyển trạng thái (Next State) |
| :--- | :--- | :--- |
| `ACQ_IDLE` | Không gọi API; mở đầu chu kỳ thu thập mới. | Luôn chuyển sang `ACQ_WAIT_BUFFER`. |
| `ACQ_WAIT_BUFFER` | Gọi `k_msgq_get()` để lấy 1 buffer trống; nếu chưa có sẵn thì gọi `ad8232_stop()` để tạm dừng DMA ECG rồi chờ đến khi Storage trả về (nếu dừng lỗi thì gọi `k_msleep()` nghỉ ngắn). Chép nốt phần dữ liệu dư từ chu kỳ trước (nếu có) vào đầu buffer mới. | Có buffer hợp lệ → `ACQ_WAIT_SAMPLE`.<br/>Lỗi lấy buffer / dừng DMA → ở lại `ACQ_WAIT_BUFFER`. |
| `ACQ_WAIT_SAMPLE` | Nếu DMA chưa chạy thì gọi `ad8232_start()` để bật lấy mẫu 500 Hz, sau đó gọi `ad8232_buffer_get()` chờ nhận đủ 1 khối mẫu ECG mới (nếu lỗi thì gọi `ad8232_stop()` và `k_msleep()` nghỉ ngắn trước khi thử lại). | Nhận đủ khối mẫu → `ACQ_READ_SAMPLE`.<br/>Lỗi khởi chạy hoặc nhận DMA → dừng DMA, thử lại tại `ACQ_WAIT_SAMPLE`. |
| `ACQ_READ_SAMPLE` | Xử lý mẫu ECG, gọi `ad8232_buffer_release()` trả vùng nhớ DMA ngay (nếu lỗi thì gọi `ad8232_stop()`), gọi `bmi323_read_raw_sample()` đọc 1 mẫu IMU, rồi đóng gói bằng `sys_put_le16()` và chép nối tiếp vào buffer đang ghi. | Buffer đã đầy → `ACQ_SUBMIT`.<br/>Buffer còn chỗ hoặc lỗi trả DMA → `ACQ_WAIT_SAMPLE`. |
| `ACQ_SUBMIT` | Gọi `k_msgq_put()` để đẩy buffer đã đầy sang hàng đợi cho Storage Thread. | Đẩy thành công → `ACQ_DONE`.<br/>Hàng đợi đầy (hết thời gian chờ) → ở lại `ACQ_SUBMIT` thử lại. |
| `ACQ_DONE` | Không gọi API; kết thúc quyền sở hữu buffer vừa nộp và đặt lại trạng thái cho chu kỳ mới (giữ nguyên phần gói dư nếu bị cắt ngang ranh giới). | Luôn quay về `ACQ_IDLE`. |

---

## 3. Storage Thread (`storage_thread`)

```mermaid
stateDiagram-v2
    [*] --> STORAGE_IDLE

    STORAGE_IDLE --> STORAGE_WAIT_WRITE_READY : Nhận được buffer đầy
    STORAGE_IDLE --> STORAGE_IDLE : Chưa có buffer

    STORAGE_WAIT_WRITE_READY --> STORAGE_WRITE_DATA : Đã khóa Flash và còn chỗ trống
    STORAGE_WAIT_WRITE_READY --> STORAGE_WAIT_WRITE_READY : Flash đầy hoặc lỗi kiểm tra

    STORAGE_WRITE_DATA --> STORAGE_DONE : Ghi xong và đã mở khóa Flash
    STORAGE_WRITE_DATA --> STORAGE_WRITE_DATA : Lỗi ghi hoặc chưa mở khóa được

    STORAGE_DONE --> STORAGE_IDLE : Đã trả buffer trống về Acquisition
    STORAGE_DONE --> STORAGE_DONE : Lỗi trả buffer (thử lại)
```

| State | Hành động (Action) | Chuyển trạng thái (Next State) |
| :--- | :--- | :--- |
| `STORAGE_IDLE` | Gọi `k_msgq_get()` để ngủ chờ nhận 1 buffer đầy từ hàng đợi do Acquisition gửi sang. | Nhận được buffer hợp lệ → `STORAGE_WAIT_WRITE_READY`.<br/>Lỗi nhận → ở lại `STORAGE_IDLE`. |
| `STORAGE_WAIT_WRITE_READY` | Gọi `k_mutex_lock()` để xin khóa độc quyền Flash, rồi gọi `storage_check_write_space()` để kiểm tra còn đủ dung lượng ghi 1 trang mới. Nếu Flash đầy hoặc lỗi thì gọi `k_mutex_unlock()` để nhả khóa ngay (cho BLE vào đọc/xóa) và gọi `k_sleep()` nghỉ ngắn khi Flash đầy. | Còn chỗ trống (giữ nguyên khóa) → `STORAGE_WRITE_DATA`.<br/>Hết chỗ hoặc lỗi → ở lại `STORAGE_WAIT_WRITE_READY`. |
| `STORAGE_WRITE_DATA` | Gọi `storage_write()` để ghi buffer thành 1 trang xuống Flash (thành công thì gọi `storage_get_data_size()` cập nhật dung lượng), sau đó gọi `k_mutex_unlock()` để nhả khóa Flash (nếu ghi lỗi thì gọi `k_sleep()` nghỉ ngắn). | Ghi thành công và đã nhả khóa → `STORAGE_DONE`.<br/>Chưa nhả được khóa hoặc ghi lỗi → ở lại `STORAGE_WRITE_DATA`. |
| `STORAGE_DONE` | Gọi `k_msgq_put()` để trả buffer trống về lại hàng đợi cho Acquisition tái sử dụng và xóa trạng thái chu kỳ. | Trả thành công → `STORAGE_IDLE`.<br/>Lỗi trả hàng đợi → ở lại `STORAGE_DONE` thử lại. |

---

## 4. BLE Thread (`ble_thread`)

```mermaid
stateDiagram-v2
    [*] --> ble_app_idle

    ble_app_idle --> ble_app_received_cmd : Nhận lệnh đọc dữ liệu từ App
    ble_app_idle --> ble_app_idle : Chưa có lệnh hợp lệ

    ble_app_received_cmd --> ble_app_handle_cmd : Lệnh hợp lệ và đã khóa Flash
    ble_app_received_cmd --> ble_app_done : Lệnh sai hoặc không khóa được Flash

    ble_app_handle_cmd --> ble_app_wait_reply : Đã gửi 1 khung dữ liệu / kết thúc
    ble_app_handle_cmd --> ble_app_handle_cmd : Bỏ qua trang trống
    ble_app_handle_cmd --> ble_app_done : Lỗi đọc Flash hoặc gửi BLE

    ble_app_wait_reply --> ble_app_handle_cmd : Nhận ACK (còn dữ liệu)
    ble_app_wait_reply --> ble_app_done : Nhận ACK cho gói kết thúc (đã xóa Flash)
    ble_app_wait_reply --> ble_app_handle_cmd : Nhận NACK hoặc quá hạn (còn lượt gửi lại)
    ble_app_wait_reply --> ble_app_done : Quá số lần gửi lại / mất kết nối / lỗi xóa Flash

    ble_app_done --> ble_app_idle : Đã dọn dẹp và mở khóa Flash
    ble_app_done --> ble_app_done : Chưa mở khóa được (thử lại)
```

| State | Hành động (Action) | Chuyển trạng thái (Next State) |
| :--- | :--- | :--- |
| `ble_app_idle` | Gọi `k_msgq_get()` để ngủ chờ sự kiện BLE; nhận lệnh đọc dữ liệu từ App và giữ kết nối phiên, còn các sự kiện không liên quan thì gọi `bt_conn_unref()` để giải phóng tham chiếu kết nối. | Nhận đúng lệnh đọc dữ liệu → `ble_app_received_cmd`.<br/>Sự kiện khác hoặc chưa có lệnh → ở lại `ble_app_idle`. |
| `ble_app_received_cmd` | Kiểm tra hợp lệ lệnh đọc, gọi `k_mutex_lock()` để xin khóa độc quyền Flash xuyên suốt phiên và gọi `storage_get_data_size()` để lấy tổng dung lượng dữ liệu hiện có (nếu lỗi thì gọi `k_mutex_unlock()` để nhả khóa). | Hợp lệ và đã khóa Flash → `ble_app_handle_cmd`.<br/>Không hợp lệ hoặc lỗi khóa Flash → `ble_app_done`. |
| `ble_app_handle_cmd` | Gọi `bt_gatt_get_mtu()` để kiểm tra MTU, gọi `storage_read()` để đọc từng trang Flash và gọi `crc16_ccitt()` để kiểm tra CRC trang (bỏ qua trang trống), cắt khung dữ liệu hoặc khung kết thúc rồi gọi `crc16_itu_t()` gắn CRC, cuối cùng gọi `bt_nus_send()` để gửi và gọi `k_uptime_get()` đặt mốc timeout chờ ACK. | Gửi thành công → `ble_app_wait_reply`.<br/>Gặp trang trống → bỏ qua, ở lại `ble_app_handle_cmd`.<br/>Lỗi đọc Flash / gửi BLE → `ble_app_done`. |
| `ble_app_wait_reply` | Gọi `k_msgq_get()` để chờ phản hồi ACK/NACK và gọi `k_uptime_get()` để kiểm tra quá hạn (gọi `bt_conn_unref()` giải phóng tham chiếu sự kiện). Nếu nhận ACK cho khung kết thúc thì gọi `storage_erase_all_datas()` để xóa toàn bộ dữ liệu Flash đã truyền. | Nhận ACK (còn dữ liệu) → `ble_app_handle_cmd`.<br/>Nhận ACK gói kết thúc & xóa Flash xong → `ble_app_done`.<br/>NACK hoặc quá hạn (chưa hết lượt thử lại) → `ble_app_handle_cmd`.<br/>Hết lượt thử lại / mất kết nối / lỗi xóa Flash → `ble_app_done`. |
| `ble_app_done` | Gọi `k_mutex_unlock()` để mở khóa Flash (nếu lỗi thì gọi `k_sleep()` nghỉ ngắn trước khi thử lại), gọi `bt_conn_unref()` để giải phóng tham chiếu kết nối phiên và đặt lại trạng thái về ban đầu. | Đã mở khóa Flash → `ble_app_idle`.<br/>Lỗi mở khóa → ở lại `ble_app_done` thử lại. |
