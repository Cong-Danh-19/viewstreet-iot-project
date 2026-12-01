# Báo Cáo Cải Tiến Thiết Kế Luồng Dữ Liệu Camera (ESP32-CAM → Backend → Web Dashboard)

Tài liệu này ghi nhận chi tiết các vấn đề gây **chập chờn, giật/lag** trong thiết kế luồng truyền hình ảnh Camera trước đây và toàn bộ các cải tiến kiến trúc đã được triển khai đồng bộ trên cả **3 tầng** (Firmware ESP32-CAM, Backend Node.js và Frontend Dashboard).

---

## 1. Kiến Trúc Luồng Dữ Liệu: Trước vs. Sau Cải Tiến

### 1.1. Thiết kế cũ (Gây nghẽn & giật lag)

```mermaid
flowchart LR
    subgraph ESP32_Old["ESP32-CAM (1 Luồng loop duy nhất)"]
        A1["MQTT reconnect (block 4s) / I2C / mDNS"] --> A2["Chụp JPEG (10s hoặc 450ms)"]
        A2 --> A3["Mở TCP mới + HTTP POST + Đóng TCP"]
    end

    subgraph BE_Old["Backend Node.js (Đồng bộ chặn DB)"]
        B1["POST /api/camera/upload"] --> B2["INSERT + DELETE BYTEA (PostgreSQL)"]
        B2 --> B3["syncTopology() (PostgreSQL)"]
        B3 --> B4["Mã hoá Base64 + emit camera_frame"]
        B4 --> B5["emit network_update (mỗi khung hình)"]
    end

    subgraph FE_Old["Frontend Web"]
        C1["Chế độ mặc định: Ảnh mới nhất (Base64)"]
        C2["Mỗi network_update gọi select_node -> InfluxDB Flux"]
        C3["Ghi không giới hạn DOM #eventLog"]
    end

    A3 --> B1
    B4 --> C1
    B5 --> C2
```

**Các nút thắt nghiêm trọng trong thiết kế cũ:**

1. **Chặn luồng đơn trên ESP32-CAM**: Camera, MQTT, cảm biến I2C và dò tìm mDNS chạy chung 1 vòng `loop()`. Mỗi khi MQTT mất kết nối hoặc thử kết nối lại (`setSocketTimeout(4)`), camera bị đứng cứng 2–4 giây liên tục.
2. **Đóng/mở socket TCP trên mỗi khung hình**: Mỗi lần gọi `uploadCameraFrame()` tạo mới `HTTPClient` + `WiFiClient`, bắt tay TCP 3 bước rồi đóng kết nối (`http.end()`), tốn 150–400 ms/ảnh và dễ nghẽn bảng socket `TIME_WAIT`.
3. **Chế độ mặc định quá chậm**: `camMode` mặc định là `PERIODIC` (10 giây/ảnh), kể cả khi chuyển `CONTINUOUS` vẫn bị giới hạn ở `450 ms`/ảnh (~2.2 FPS).
4. **Backend chặn bởi PostgreSQL trên đường truyền trực tiếp**: Mỗi khung ảnh đều phải chờ `INSERT BYTEA` + `DELETE OFFSET` + `syncTopology()` ghi xuống ổ đĩa PostgreSQL xong mới trả `HTTP 200` cho ESP32 và mới đẩy ảnh ra trình duyệt.
5. **Hiệu ứng khuếch đại tải sang InfluxDB & DOM**: Mỗi khung ảnh phát `network_update` khiến Frontend gọi lại `select_node` (truy vấn Flux 7 ngày trên InfluxDB + vẽ lại toàn bộ SVG định tuyến), cộng thêm mã hoá Base64 và nhồi vô hạn thẻ `<div>` vào `#eventLog`.

---

### 1.2. Thiết kế mới (Đa lõi, Non-blocking, Keep-Alive & RAM Relay)

```mermaid
flowchart LR
    subgraph ESP32_New["ESP32-CAM (Dual-Core FreeRTOS)"]
        direction TB
        Core1["Core 1: loop()\nWi-Fi, MQTT (timeout 2s), I2C, mDNS, OTA"]
        Core0["Core 0: cameraTask()\nChụp JPEG (80ms) -> HTTP Keep-Alive + TCP_NODELAY"]
        Core1 -. "backendUrlMux (Spinlock)" .-> Core0
    end

    subgraph BE_New["Backend Node.js (RAM-First Pipeline)"]
        D1["POST /api/camera/upload\n(keepAliveTimeout = 65s)"] --> D2["Lưu RAM Cache (latestFrames)"]
        D2 --> D3["Đẩy tức thì MJPEG (TCP_NODELAY + Backpressure)"]
        D2 --> D4["emit io.volatile camera_frame (Binary Buffer)"]
        D2 --> D5["Trả HTTP 200 ngay (< 1ms)"]
        D2 -. "Bất đồng bộ mỗi 2.5s" .-> D6["PostgreSQL camera_media"]
        D2 -. "Giãn cách 2s" .-> D7["emit network_update"]
    end

    subgraph FE_New["Frontend Web"]
        E1["Mặc định: Luồng trực tiếp MJPEG\n(Auto-reconnect sau 2s nếu rớt)"]
        E2["Chế độ Ảnh mới nhất: Binary Blob URL\n+ Bộ đếm FPS thực tế"]
        E3["Giãn cách cập nhật Topology (2.5s)\n+ Giới hạn #eventLog 80 dòng"]
    end

    Core0 ==>|"Persistent TCP Socket"| D1
    D3 ==> E1
    D4 -.-> E2
    D7 -.-> E3
```

---

## 2. Chi Tiết Các Thay Đổi Kỹ Thuật Theo Từng Tầng

### 2.1. Tầng Firmware ESP32-CAM (`firmware/include/config.h`, `firmware/src/main.cpp`)

1. **Tách tác vụ Camera sang nhân riêng trên FreeRTOS (`Core 0`)**:
   - Khởi tạo task chuyên biệt `xTaskCreatePinnedToCore(cameraTask, "cam_stream", 8192, nullptr, 1, nullptr, 0)` chạy trên **Core 0** để chụp và đẩy ảnh liên tục.
   - Các tác vụ MQTT (`mqtt.setSocketTimeout(2)`, `MQTT_RETRY_INTERVAL_MS = 8000`), đọc cảm biến I2C (`SENSOR_READ_INTERVAL_MS = 3000`), dò tìm Backend (`discoverBackendServer`), Serial và OTA chạy độc lập trên **Core 1** (`loop()`).
   - Đồng bộ an toàn chuỗi `activeBackendUrl` giữa 2 nhân bằng spinlock `portMUX_TYPE backendUrlMux`, và tự động tạm dừng `cameraTask` khi có `otaInProgress = true`.
2. **Tối ưu truyền tải HTTP Keep-Alive & `TCP_NODELAY`**:
   - Tái sử dụng kết nối TCP mở sẵn (`WiFiClient camNet`, `HTTPClient camHttp` với `camHttp.setReuse(true)` và `camNet.setNoDelay(true)`) kèm header `Connection: keep-alive` và đọc sạch response body nhỏ (`camHttp.getString()`) để socket không bị đóng giữa các khung hình.
3. **Tăng tần số quét & tối ưu kích thước gói ảnh**:
   - Chế độ mặc định khi khởi động chuyển sang `CamMode::CONTINUOUS`.
   - `CONTINUOUS_FRAME_INTERVAL_MS`: giảm từ `450 ms` xuống **`80 ms`** (~10–12 FPS).
   - `DEFAULT_CAMERA_INTERVAL_SEC`: giảm từ `10s` xuống **`1s`** (và cho phép cấu hình từ `0.2s` qua lệnh `set_camera`).
   - Nén JPEG tối ưu: `c.jpeg_quality = 16` (phần cứng OV2640) và `frame2jpg(fb, 65, ...)` (cảm biến RAW), kích thước khung QVGA nhỏ gọn (~4–7 KB/ảnh).
4. **Giám sát FPS qua Serial**:
   - Thay vì in log trên từng khung hình (làm chậm UART), firmware gom thống kê mỗi 5 giây: `[CAM-STATS] X.X FPS | avg Y.Y KB | ok=... err=...`.

### 2.2. Tầng Backend Server (`backend/server.js`, `backend/routes/cameraRoutes.js`, `backend/services/controlService.js`)

1. **Giữ kết nối HTTP Keep-Alive lâu dài & xử lý rớt gói êm (`backend/server.js`)**:
   - Tăng `server.keepAliveTimeout = 65000` và `server.headersTimeout = 66000` (mặc định của Node.js chỉ là 5 giây, khiến socket Keep-Alive của ESP32 bị đóng sớm khi ở chế độ chu kỳ).
   - Thêm middleware bắt gọn lỗi `request.aborted` / `ECONNRESET` khi ESP32 rớt gói Wi-Fi giữa chừng, tránh spam stack trace vào log Docker.
2. **Đệm RAM ưu tiên hiển thị tức thì (`backend/routes/cameraRoutes.js`)**:
   - Lưu khung hình mới nhất vào `latestFrames` (RAM) ngay khi nhận `POST /api/camera/upload`, đẩy tức thì ra luồng MJPEG và `io.volatile.to('cam:' + nodeId).emit('camera_frame', { jpeg: buffer, ... })` (truyền **nhị phân trực tiếp**, bỏ mã hoá Base64 nặng CPU), sau đó trả `HTTP 200` ngay cho ESP32 (`< 1 ms`).
   - `GET /api/camera/:nodeId/stream`: Bật `req.socket.setNoDelay(true)`, thêm header `X-Accel-Buffering: no`, và **gửi ngay khung ảnh đang có sẵn trong RAM** ngay khi trình duyệt vừa mở luồng (0 ms chờ khung đầu tiên).
   - **Cơ chế chống nghẽn (Backpressure)**: Trong `writeMjpegFrame()`, nếu bộ đệm socket của một trình duyệt chậm bị tồn quá `256 KB` (`res.writableLength > 256 * 1024`), Server chủ động bỏ qua khung hình đó cho riêng client đó để hình luôn bám sát thời gian thực (không bị trễ dồn 5–10 giây).
   - `GET /api/camera/:nodeId/latest`: Trả trực tiếp từ RAM cache (`< 1 ms`), chỉ đọc PostgreSQL khi mới khởi động chưa có ảnh trong RAM.
3. **Lưu PostgreSQL bất đồng bộ & giãn cách sự kiện hệ thống**:
   - Với luồng ảnh tốc độ cao từ ESP32 (`X-Node-Id`), việc ghi bảng `camera_media` vào PostgreSQL chạy nền bất đồng bộ với chu kỳ `DB_SNAPSHOT_INTERVAL_MS = 2500 ms` (vẫn lưu đầy đủ lịch sử mà không làm nghẽn luồng video). Nút test trên Web vẫn ghi đồng bộ ngay lập tức.
   - Giãn cách phát `network_update` từ luồng camera xuống `NET_UPDATE_INTERVAL_MS = 2000 ms` để tránh kích hoạt liên hoàn truy vấn InfluxDB.

### 2.3. Tầng Frontend Web (`frontend/index.html`, `frontend/app.js`)

1. **Chế độ mặc định `Luồng trực tiếp` (MJPEG)**:
   - Giao diện mở sẵn luồng HTTP MJPEG để trình duyệt giải mã trực tiếp bằng nhân C++ (không tốn CPU JavaScript cho Base64) kèm cơ chế **tự động kết nối lại sau 2 giây** nếu server khởi động lại hoặc rớt mạng tạm thời.
2. **Hiển thị nhị phân Blob URL & FPS thực tế**:
   - Ở chế độ `Ảnh mới nhất`, nhận `Buffer` nhị phân tạo `URL.createObjectURL(blob)` (tự `revokeObjectURL` khung cũ chống rò rỉ RAM).
   - Cập nhật chỉ số **FPS & dung lượng KB/frame thực tế** ngay dưới khung hình (`#cameraMeta`), không spam `#eventLog` trên từng khung hình và giới hạn tối đa **80 dòng** nhật ký trong DOM.
3. **Giãn cách cập nhật đồ thị định tuyến**:
   - Giới hạn tần suất gọi `select_node` khi nhận `network_update` tối thiểu mỗi `2.5 giây`, giữ mượt giao diện khi camera đang stream ở tốc độ cao.

---

## 3. Bảng So Sánh Hiệu Năng (Trước vs. Sau Cải Tiến)

| Tiêu chí kỹ thuật                           | Trước cải tiến                                           | Sau cải tiến                                                                                      |
| ----------------------------------------------- | ------------------------------------------------------------ | --------------------------------------------------------------------------------------------------- |
| **Kiến trúc luồng trên ESP32**        | 1 luồng `loop()` dùng chung (MQTT/I2C chặn camera)      | **2 nhân FreeRTOS**: Core 0 chuyên Camera, Core 1 chuyên MQTT/Cảm biến                   |
| **Chế độ & chu kỳ chụp mặc định** | `PERIODIC` (10s/ảnh), `CONTINUOUS` (450 ms)             | **`CONTINUOUS` (`80 ms`/ảnh)**, `PERIODIC` (`1s`/ảnh)                               |
| **Kết nối HTTP từ ESP32 → Server**    | Tạo mới & đóng socket TCP mỗi ảnh (+150–400 ms)       | **HTTP Keep-Alive (`setReuse(true)`) + `TCP_NODELAY`** (`keepAliveTimeout = 65s`)       |
| **Ghi PostgreSQL khi stream**             | Đồng bộ trên **mỗi khung hình** (chặn HTTP 200) | **RAM Cache tức thì (< 1 ms)** + ghi nền PostgreSQL mỗi **2.5s**                    |
| **Truyền ảnh Server → Browser**        | Base64 JSON qua Socket.IO (tăng 33% dung lượng)           | **HTTP MJPEG mặc định (có Backpressure)** + **Binary `Blob`** qua `io.volatile` |
| **Tác động khi mất MQTT**             | Camera đứng hình 2–4 giây mỗi chu kỳ thử lại        | **Không ảnh hưởng** (Camera chạy độc lập trên Core 0)                                |
| **Tốc độ hiển thị thực tế**        | ~0.1 – 2 FPS, giật cục và dễ trễ dồn                  | **~8 – 12 FPS** (OV2640 QVGA trên Wi-Fi LAN ổn định)                                     |

---

## 4. Danh Sách Các Tệp Đã Cập Nhật

- `firmware/include/config.h` — Giảm chu kỳ camera (`80 ms` / `1s`), điều chỉnh `SENSOR_READ_INTERVAL_MS` và `MQTT_RETRY_INTERVAL_MS`.
- `firmware/src/main.cpp` — Tách `cameraTask` chạy trên Core 0, đồng bộ spinlock `backendUrlMux`, HTTP Keep-Alive + `TCP_NODELAY`, tối ưu chất lượng JPEG và log `[CAM-STATS]`.
- `backend/server.js` — Tăng `keepAliveTimeout = 65000`, `headersTimeout = 66000` và bắt gọn lỗi `request.aborted`.
- `backend/routes/cameraRoutes.js` — Bộ đệm RAM `latestFrames`, phát MJPEG tức thì có chống nghẽn Backpressure, truyền WebSocket nhị phân `io.volatile`, ghi nền PostgreSQL theo chu kỳ 2.5s.
- `backend/services/controlService.js` — Cập nhật mặc định `set_camera` sang `CONTINUOUS` và hỗ trợ chu kỳ từ `0.2s`.
- `frontend/index.html` & `frontend/app.js` — Mặc định `Luồng trực tiếp` có tự kết nối lại sau 2s, giải mã nhị phân `Blob URL`, hiển thị FPS thực tế và giới hạn DOM `#eventLog`.
