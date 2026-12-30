# Đặc tả giao tiếp BLE — Holter Chest Node (Event Marker Trigger)

Tài liệu này mô tả các thông số BLE và định dạng gói tin để ứng dụng di động (Android / iOS) kết nối tới thiết bị **Holter Chest Node** và gửi tín hiệu đánh dấu (Event Marker) khi người dùng cảm thấy bất thường.

---

## 1. Thông tin quảng bá & Kết nối BLE

| Thông số | Giá trị | Ghi chú |
|---|---|---|
| **Vai trò thiết bị** | BLE Peripheral | BLE only (`NO_BREDR`), không hỗ trợ Bluetooth Classic |
| **Tên thiết bị (Device Name)** | `Holter-000` | Nằm trong **Scan Response** (`Complete Local Name`) |
| **Lọc khi quét (Scan Filter)** | `6e400001-b5a3-f393-e0a9-e50e24d3ca9e` | Nằm trong **Advertising Packet** (khuyến nghị lọc theo Service UUID để tương thích tốt trên cả Android & iOS) |
| **Số kết nối tối đa** | `1` | Khi ngắt kết nối, thiết bị tự động quảng bá lại ngay |
| **Bảo mật / Pairing** | Không yêu cầu | Không cần ghép đôi (pairing/bonding) hay mã PIN; kết nối và ghi GATT trực tiếp |
| **MTU / DLE / PHY** | MTU tối đa `247 B`, DLE `251 B`, hỗ trợ `2M PHY` | Gói lệnh chỉ dài `6 byte` nên hoạt động ổn định ở mọi mức MTU (kể cả MTU mặc định `23 B`) |
| **Connection Interval ưu tiên** | `7.5 ms – 15 ms` | Độ trễ phản hồi thấp khi nhấn nút |

---

## 2. GATT Service & Characteristics

> **Lưu ý quan trọng:** Các UUID dưới đây là bản **tuỳ biến** từ Nordic UART Service (NUS), **khác với UUID NUS mặc định**. Vui lòng sao chép chính xác từng ký tự.

| Thành phần | UUID (128-bit) | Properties | Chiều dữ liệu |
|---|---|---|---|
| **Primary Service** | `6e400001-b5a3-f393-e0a9-e50e24d3ca9e` | — | Dịch vụ chính |
| **RX Characteristic** | `6e400002-b5a3-f393-e0a9-e51e24dcca9e` | `Write`, `Write Without Response` | **App → Thiết bị** (gửi lệnh trigger) |
| **TX Characteristic** | `6e400003-b5a3-f393-e0a9-e51e24dcca9e` | `Notify` (CCCD `0x2902`) | **Thiết bị → App** (trả gói ACK xác nhận) |

### Luồng kết nối khuyến nghị trên App
1. **Scan** thiết bị theo Service UUID `6e400001-b5a3-f393-e0a9-e50e24d3ca9e` (hoặc tên `Holter-000`).
2. **Connect** → **Discover Services & Characteristics**.
3. **Subscribe Notify** trên **TX Characteristic** (`6e400003-b5a3-f393-e0a9-e51e24dcca9e`, ghi `0x0001` vào CCCD) để nhận phản hồi xác nhận.
4. Khi người dùng nhấn nút đánh dấu bất thường → ghi gói `CMD_MARK_EVENT` (6 byte) vào **RX Characteristic** (`6e400002-b5a3-f393-e0a9-e51e24dcca9e`, khuyến nghị dùng `Write With Response`).
5. Chờ nhận gói `EVT_MARK_ACK` (6 byte) qua **TX Notify** khớp đúng `SEQ` để hiển thị trạng thái *"Đã đánh dấu thành công"* cho người dùng.

---

## 3. Định dạng gói tin Trigger (Event Marker)

- **Thứ tự byte (Endianness):** **Little-Endian** cho tất cả các trường nhiều byte (`SEQ`, `CRC16`).
- **Thuật toán kiểm tra lỗi:** **CRC-16/CCITT-FALSE**
  - `Polynomial`: `0x1021`
  - `Initial value`: `0xFFFF`
  - `Reflect In`: `false`
  - `Reflect Out`: `false`
  - `XOR Out`: `0x0000`
- **Các mã `TYPE` đã dùng/dự phòng trong hệ thống:** `0x02` (DATA), `0x05` (END), `0xA0` (ACK), `0xA1` (NACK), `0xAA` (READ_STORAGE). Nhóm lệnh Event Marker dùng **`0xB0`** và **`0xB1`**.

### 3.1. App → Thiết bị: `CMD_MARK_EVENT` (6 byte, ghi vào RX)

| Offset | Kích thước | Trường | Kiểu | Giá trị / Ý nghĩa |
|---|---|---|---|---|
| `0` | `1 B` | `TYPE` | `uint8` | Cố định **`0xB0`** (`CMD_MARK_EVENT`) |
| `1..2` | `2 B` | `SEQ` | `uint16` (LE) | Số thứ tự tăng `+1` cho mỗi lần nhấn nút (`0..65535`, wrap về `0`), dùng để chống đánh dấu trùng khi retry |
| `3` | `1 B` | `EVENT_CODE` | `uint8` | Mã sự kiện (xem bảng dưới; mặc định **`0x01`**) |
| `4..5` | `2 B` | `CRC16` | `uint16` (LE) | CRC-16/CCITT-FALSE tính trên 4 byte `[0..3]` |

**Bảng mã `EVENT_CODE`:**

| Giá trị | Ý nghĩa |
|---|---|
| `0x01` | Đánh dấu bất thường chung *(mặc định cho nút bấm đơn)* |
| `0x02` | Hồi hộp / đánh trống ngực *(dự phòng mở rộng)* |
| `0x03` | Đau tức ngực *(dự phòng mở rộng)* |
| `0x04` | Chóng mặt / khó thở *(dự phòng mở rộng)* |

### 3.2. Thiết bị → App: `EVT_MARK_ACK` (6 byte, Notify qua TX)

| Offset | Kích thước | Trường | Kiểu | Giá trị / Ý nghĩa |
|---|---|---|---|---|
| `0` | `1 B` | `TYPE` | `uint8` | Cố định **`0xB1`** (`EVT_MARK_ACK`) |
| `1..2` | `2 B` | `SEQ` | `uint16` (LE) | Lặp lại đúng `SEQ` của gói `CMD_MARK_EVENT` vừa nhận |
| `3` | `1 B` | `STATUS` | `uint8` | `0x00` = Thành công; `0x01` = Lỗi CRC/khung tin; `0x02` = Thiết bị chưa ở trạng thái ghi |
| `4..5` | `2 B` | `CRC16` | `uint16` (LE) | CRC-16/CCITT-FALSE tính trên 4 byte `[0..3]` |

---

## 4. Quy tắc Retry & Chống gửi trùng

1. Khi người dùng nhấn nút, App gửi `CMD_MARK_EVENT` với `SEQ = N` và chờ `EVT_MARK_ACK` có cùng `SEQ = N` trong **`1000–2000 ms`**.
2. Nếu hết thời gian chờ chưa nhận được ACK (hoặc nhận `STATUS = 0x01`), App gửi lại **giữ nguyên `SEQ = N`** (tối đa **3 lần**).
3. Nếu thiết bị nhận lại đúng `SEQ = N` đã xử lý trước đó, thiết bị sẽ trả lại `EVT_MARK_ACK` (`STATUS = 0x00`) mà **không đánh dấu trùng 2 lần**.
4. App chỉ tăng `SEQ = (N + 1) & 0xFFFF` cho lần nhấn nút mới tiếp theo.

---

## 5. Tham chiếu tính CRC-16 & Test Vector

### Hàm mẫu CRC-16/CCITT-FALSE (pseudocode / JavaScript / Dart / Kotlin tương đương)

```c
uint16_t crc16_ccitt_false(const uint8_t *data, size_t len) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++) {
            if (crc & 0x8000) {
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}
```

### Test Vector đối chiếu nhanh

1. **App gửi nút bấm lần `SEQ = 1`, `EVENT_CODE = 0x01`:**
   - 4 byte đầu `[0..3]`: `B0 01 00 01`
   - `CRC16`: `0x5200` → Little-Endian: `00 52`
   - **Gói 6 byte ghi vào RX:** `B0 01 00 01 00 52`

2. **Thiết bị trả ACK thành công (`SEQ = 1`, `STATUS = 0x00`):**
   - 4 byte đầu `[0..3]`: `B1 01 00 00`
   - `CRC16`: `0x3495` → Little-Endian: `95 34`
   - **Gói 6 byte nhận qua TX Notify:** `B1 01 00 00 95 34`
