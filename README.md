# ViewStreet IoT Platform

**Hệ thống Giám sát Tuyến đường & Điều khiển Đèn đường Thông minh tích hợp Camera trên nền tảng AI-Thinker ESP32-CAM, Node.js, PostgreSQL, InfluxDB và Docker.**

---

## Mục lục

1. [Tổng quan & Kiến trúc Hệ thống](#1-tổng-quan--kiến-trúc-hệ-thống)
2. [Thiết kế Phần cứng & Sơ đồ Đấu nối (AI-Thinker ESP32-CAM)](#2-thiết-kế-phần-cứng--sơ-đồ-đấu-nối-ai-thinker-esp32-cam)
3. [Kiến trúc Firmware Đa nhân & Thuật toán Chiếu sáng tại Biên](#3-kiến-trúc-firmware-đa-nhân--thuật-toán-chiếu-sáng-tại-biên)
4. [Truyền thông Hai Luồng, REST API & Cơ sở dữ liệu Lai](#4-truyền-thông-hai-luồng-rest-api--cơ-sở-dữ-liệu-lai)
5. [Định tuyến Cân bằng Tải (Dijkstra) & Hướng Mở rộng Thực tế](#5-định-tuyến-cân-bằng-tải-dijkstra--hướng-mở-rộng-thực-tế)
6. [Hướng dẫn Cài đặt & Vận hành (Instructions)](#6-hướng-dẫn-cài-đặt--vận-hành-instructions)

---

## 1. Tổng quan & Kiến trúc Hệ thống

Hệ thống **ViewStreet IoT** được thiết kế theo kiến trúc **4 tầng** (*Edge — Truyền thông/Định tuyến — Backend/Broker — Cơ sở dữ liệu Lai & Dashboard*), giải quyết đồng thời hai luồng dữ liệu có đặc trưng băng thông trái ngược trên cùng một vi điều khiển nhúng:

- **Luồng hình ảnh giám sát băng thông cao, độ trễ thấp:** đẩy khung hình JPEG qua HTTP `Keep-Alive` và phát trực tiếp MJPEG / WebSocket từ RAM.
- **Luồng cảm biến & điều khiển tin cậy tại biên:** đọc BH1750, DHT11, PIR; tự động điều sáng LED bằng PWM ngay tại trụ (tự trị khi mất mạng) và đồng bộ trạng thái / nhận lệnh điều khiển từ xa có phản hồi `ACK` qua MQTT (Adafruit IO).

```mermaid
flowchart LR
    subgraph EDGE["1. Tầng Thiết bị Biên (ESP32-CAM Dual-Core)"]
        CAM["Camera OV2640/GC2145\n(Core 0 - I2C_NUM_1)"]
        SENS["BH1750 + PIR + DHT11\n(Core 1 - I2C_NUM_0 / GPIO)"]
        LED["PWM Flash LED\n(Edge Control + Hysteresis)"]
        SENS --> LED
    end

    subgraph NET["2. Tầng Truyền thông & Định tuyến"]
        HTTP_PIPE["Pipeline A: HTTP Keep-Alive\n(Binary JPEG, TCP_NODELAY)"]
        MQTT_PIPE["Pipeline B: Adafruit IO MQTT\n(Telemetry & Control + ACK)"]
        MESH["Mở rộng Thực tế: ESP-NOW Multi-Hop\n(Leaf -> Relay -> Gateway)"]
    end

    subgraph SERVER["3. Tầng Backend (Node.js / Docker)"]
        API["Express + Socket.IO\n(RAM Frame Cache & Backpressure)"]
        ROUTE["Dijkstra Cost Routing\n(RSSI / Battery / Load)"]
        CTRL["Control & Registry Gatekeeper\n(ADMIN_TOKEN + Node Approval)"]
    end

    subgraph DB_UI["4. Tầng Lưu trữ Lai & Giao diện"]
        PG[("PostgreSQL 16\nNodes, Config, Logs, BYTEA Media")]
        INF[("InfluxDB 2.7\nTime-Series Sensor History")]
        WEB["Real-Time Web Dashboard\n(MJPEG + Dual-Axis Chart + SVG Topology)"]
    end

    CAM --> HTTP_PIPE --> API
    SENS --> MQTT_PIPE --> API
    SENS -.-> MESH -.-> MQTT_PIPE
    API --> ROUTE
    API --> CTRL
    API --> PG
    API --> INF
    API <--> WEB
```

### Cấu trúc thư mục dự án

```text
viewstreet-iot-project/
├── backend/                 # Node.js (Express, Socket.IO, MQTT, Dijkstra, PostgreSQL, InfluxDB)
│   ├── config/              # Kết nối Adafruit IO, PostgreSQL, InfluxDB, biến môi trường
│   ├── handlers/            # Xử lý sự kiện MQTT và WebSocket
│   ├── repositories/        # Truy vấn PostgreSQL & InfluxDB
│   ├── routes/              # REST API Camera (/api/camera/*)
│   └── services/            # StateManager, ControlService, RoutingService, AlertService, Registry
├── firmware/                # Firmware ESP32-CAM (PlatformIO / C++ Arduino)
│   ├── include/             # config.h (pinout, thông số mặc định), secrets.h.example
│   └── src/                 # 7 module độc lập (Camera, Sensor, PIR, LED, WiFi, MQTT, Debug)
├── frontend/                # Web Dashboard (HTML5, Tailwind CSS, Chart.js, Socket.IO, SVG Topology)
├── docker-compose.yml       # Cụm 3 container: postgres, influxdb, web
├── simulate-sensors.js      # Chương trình giả lập cảm biến đa node qua MQTTS
├── start.bat                # Script khởi chạy nhanh Docker & mở Dashboard trên Windows
└── simulate.bat             # Script chạy nhanh mô phỏng cảm biến trên Windows
```

---

## 2. Thiết kế Phần cứng & Sơ đồ Đấu nối (AI-Thinker ESP32-CAM)

Sơ đồ chân thực tế được đồng bộ 100% với cấu hình firmware trong [`firmware/include/config.h`](./firmware/include/config.h), tách biệt triệt để bus cảm biến ngoài và bus camera nội bộ.

### 2.1. Bảng đấu nối tổng hợp (Pin Mapping)

| Linh kiện | Chân trên linh kiện | Chân trên ESP32-CAM | Giao thức / Chức năng | Ghi chú kỹ thuật |
| :--- | :--- | :--- | :--- | :--- |
| **BH1750** *(Ánh sáng)* | `VCC` / `GND` | **`3V3`** / **`GND`** | Nguồn 3.3V | Mass chung toàn mạch |
| | `SDA` / `SCL` | **`IO13`** / **`IO14`** | I2C (`I2C_NUM_0`, `100 kHz`) | Địa chỉ mặc định `0x23` (`ADDR` để trống hoặc `GND`) |
| **DHT11** *(Module 3 chân)* | **`S`** *(Trái)* | **`IO15`** | Single-Wire Digital | `IO15` (`MTDO`) không gây treo boot như `IO12` |
| | **`+`** *(Giữa)* / **`-`** *(Phải)* | **`3V3`** / **`GND`** | Nguồn 3.3V | Có sẵn trở kéo lên `10kΩ` trên bo mạch đen |
| **PIR** *(Chuyển động)* | `VCC` / `GND` | **`5V`** / **`GND`** | Nguồn nuôi PIR | `HC-SR501` dùng `5V` (`AM312` dùng `3V3`), chân `OUT` mức `3.3V` |
| | `OUT` | **`IO2`** | Digital Input (`Active-HIGH`) | `LOW (0V)` khi nghỉ, `HIGH (3.3V)` khi có người; chống dội `100 ms` |
| **Đèn Flash LED** *(Tích hợp)* | *Onboard White LED* | **`IO4`** | PWM (`LEDC_CH_2`, `5 kHz`, 8-bit) | Độc lập với `LEDC_CH_0` của Camera; giới hạn duty `45/255` |
| **Camera OV2640 / GC2145** | *Cáp FPC 24 chân* | *Nội bộ (`IO26/27`)* | DVP + SCCB (`I2C_NUM_1`) | Tách biệt hoàn toàn với bus I2C cảm biến ngoài |
| **Đế nạp USB-TTL (CH340)** | `TX` / `RX` | **`U0R (IO3)`** / **`U0T (IO1)`** | UART0 (`115200 baud`) | Nạp firmware & xuất log chẩn đoán Serial |

> **Lưu ý nếu dùng DHT11 rời 4 chân trần:** nhìn thẳng mặt lưới xanh, chân hướng xuống, thứ tự **Trái → Phải**: `Chân 1 (VCC) → 3V3` | `Chân 2 (DATA) → IO15` | `Chân 3 (NC) → Trống` | `Chân 4 (GND) → GND`.

### 2.2. Sơ đồ vị trí chân vật lý trên board AI-Thinker ESP32-CAM

Nhìn từ mặt sau in chữ (ăng-ten Wi-Fi hướng lên trên):

```text
                 +-----------------------+
                 |     [ ĂNG-TEN ]       |
                 |                       |
    5V  <-- [5V ]|o                     o|[3V3] --> VCC (BH1750, DHT11 '+')
   GND  <-- [GND]|o                     o|[IO16]    (KHÔNG DÙNG - CS# PSRAM)
(Trống)     [IO12]|o                    o|[IO0 ]    (KHÔNG DÙNG - XCLK & Boot)
BH1750 SDA -[IO13]|o   ESP32-CAM        o|[GND ] --> GND chung (BH1750, DHT11 '-', PIR)
DHT11 'S' --[IO15]|o   AI-THINKER       o|[VCC ]    (Không cấp cảm biến vào chân này)
BH1750 SCL -[IO14]|o                    o|[U0R ]    (GPIO3 - UART0 RX đế nạp USB)
PIR 'OUT' --[IO2 ]|o                    o|[U0T ]    (GPIO1 - UART0 TX đế nạp USB)
(Flash LED) [IO4 ]|o                    o|[GND ] --> GND chung
                 +-----------------------+
```

> **Cảnh báo dễ cắm nhầm:** Ở hàng chân bên trái, chân **`IO15` nằm kẹp giữa `IO13` và `IO14`** (`IO13 → IO15 → IO14`).

### 2.3. Các chân hạn chế & lưu ý phần cứng bắt buộc

| Chân / Ngoại vi | Lưu ý kỹ thuật |
| :--- | :--- |
| **`IO12` (`MTDI`)** | Chọn điện áp Flash lúc boot — nếu bị kéo `HIGH` sẽ chọn nhầm `1.8V` gây treo boot lặp. |
| **`IO16`** | Nối nội bộ với chân `CS#` của PSRAM phục vụ Camera — không được sử dụng cho ngoại vi khác. |
| **`IO0`** | Dùng cho xung `XCLK (20 MHz)` của Camera và chọn chế độ nạp (`LOW` = Download Boot). **Phải rút hoàn toàn dây `IO0–GND` sau khi nạp** trước khi cấp nguồn độc lập. |
| **`IO2` (PIR)** | Hoạt động bình thường khi chạy độc lập. Khi bấm nạp code qua USB, giữ không kích hoạt PIR trong ~2 giây đầu để `IO2` ở mức `LOW`. |
| **Khe thẻ microSD** | **Không lắp thẻ nhớ** và không gọi `SD_MMC.begin()` vì dùng chung `IO2, IO4, IO12, IO13, IO14, IO15`. |

---

## 3. Kiến trúc Firmware Đa nhân & Thuật toán Chiếu sáng tại Biên

### 3.1. Kiến trúc 7 module trên hai nhân FreeRTOS (`firmware/src/`)

- **`CameraManager` (Core 0, Stack `12 KB`)**: Chạy tác vụ `cam_stream` độc lập, hỗ trợ cả cảm biến JPEG phần cứng (**OV2640**) lẫn RAW (**GC2145** nén `frame2jpg()`), độ phân giải QVGA (`320×240`, dự phòng QQVGA nếu thiếu PSRAM). Duy trì **HTTP Keep-Alive** (`TCP_NODELAY`, xả body không cấp phát Heap) để chạy bền bỉ 24/7.
- **`SensorManager` (Core 1)**: Đọc `BH1750` mỗi `500 ms` (tự quét lại bus I2C mỗi `30 s` nếu mất ACK); đọc `DHT11` bằng **máy trạng thái 2 pha bất đồng bộ** (`0 ms` chặn `delay()`, chu kỳ `2.5 s`, chịu lỗi thoáng qua tối đa 2 lần trượt xung trước khi báo lỗi `DHT11`).
- **`PIRManager` (Core 1)**: Chống dội cứng `100 ms`, bắt sườn lên kích hoạt gửi gấp bản tin MQTT (giãn cách tối thiểu `2.2 s`) và duy trì cửa sổ giữ sáng `motionHoldSec`.
- **`LEDManager` (Core 1 — Edge Computing)**: Điều khiển PWM đèn `IO4` độc lập ngay cả khi mất mạng.
- **`WiFiManager` (Core 1)**: Tắt Brownout sớm lúc khởi động, giới hạn phát RF `15 dBm` chống sụt áp 5V, tự reconnect và tự dò địa chỉ Backend qua **Gateway Probe (`:3000`) + mDNS (`<BACKEND_MDNS_HOST>.local`)** (hỗ trợ cả `https://` qua Ngrok/Cloudflare Tunnel).
- **`MQTTManager` (Core 1)**: Định danh `NodeID` tự động từ MAC eFuse (ví dụ `node_98b78c`), gửi JSON telemetry định kỳ `6 s` (`< 30 gói/phút`), nhận lệnh điều khiển/đồng bộ `sync`, phản hồi `ACK` và điều phối cập nhật **OTA** an toàn (tạm dừng camera Core 0 trước khi ghi Flash).
- **`DebugManager`**: Ghi log phân loại `[HW-ERR]` / `[NET-ERR]` nguyên tử giữa 2 nhân qua UART0 (`115200 baud`).

### 3.2. Quy tắc điều khiển đèn đường thông minh (`LEDManager.h`)

Hỗ trợ 4 chế độ điều khiển từ xa (`AUTO`, `ECO`, `MANUAL`, `EMERGENCY`), với ngưỡng tối mặc định `80 Lux` và vùng trễ **Hysteresis `+15%`** (bật khi `< 80 Lux`, tắt khi `≥ 92 Lux`):

- **`AUTO` (Mặc định):**
  - Trời sáng (`Lux ≥ 80`, tắt hẳn khi `≥ 92 Lux`): LED tắt **`0%`** (kể cả khi có PIR).
  - Trời tối, không có người (`PIR = LOW`): tự động sáng nền và **nội suy mượt `20% → 40%`** theo độ tối môi trường.
  - Trời tối, phát hiện chuyển động (`PIR = HIGH`): lập tức tăng **`100%`** và **giữ sáng `10 giây`** sau khi hết chuyển động rồi hạ về mức nền.
- **`ECO`:** Trời sáng `0%`; trời tối đường vắng nội suy **`10% → 25%`**; có người sáng **`70%`**.
- **`MANUAL` / `EMERGENCY`:** Xuất mức cố định `0–100%` (`MANUAL`) hoặc luôn sáng **`100%`** (`EMERGENCY`).

---

## 4. Truyền thông Hai Luồng, REST API & Cơ sở dữ liệu Lai

### 4.1. Tách biệt luồng HTTP Camera và MQTT Telemetry

| Tiêu chí | Luồng A: Camera (`HTTP Keep-Alive`) | Luồng B: Cảm biến & Điều khiển (`MQTT`) |
| :--- | :--- | :--- |
| **Kích thước & Tần suất** | `4–15 KB/khung`, `10–12.5 FPS` (`CONTINUOUS`), định kỳ (`PERIODIC`) hoặc `OFF` | `~140–170 bytes JSON`, định kỳ `6 s` (hoặc sớm `≥ 2.2 s` khi PIR kích) |
| **Xử lý tại Backend** | Đệm RAM (`latestFrames`) → phát thẳng **MJPEG** (`< 1 ms`) có chống nghẽn Backpressure (`256 KB`); lưu nền PostgreSQL mỗi `2.5 s` | Cập nhật trạng thái RAM → ghi chuỗi thời gian **InfluxDB** → phát Socket.IO & đồng bộ `sync` khi node kết nối lại |

### 4.2. REST API Camera (`/api/camera/*`)

- `POST /api/camera/upload?nodeId=<id>&type=image|video` — Nhận khung hình JPEG/PNG hoặc video MP4 trực tiếp từ ESP32-CAM.
- `GET /api/camera/:nodeId/stream` — Phát luồng video HTTP MJPEG trực tiếp lên Dashboard.
- `GET /api/camera/:nodeId/latest` — Trả ảnh mới nhất ưu tiên từ RAM (`< 1 ms`), dự phòng từ PostgreSQL.
- `GET /api/camera/:nodeId/history?limit=20` — Liệt kê lịch sử ảnh/video lưu trong PostgreSQL.
- `GET /api/camera/media/:id` — Tải trực tiếp ảnh/video nhị phân theo ID.

### 4.3. Kiến trúc Cơ sở dữ liệu Lai

- **InfluxDB 2.7 (`http://localhost:8086`)**: Lưu chuỗi thời gian cảm biến trong measurement `node_telemetry` (tag `nodeId`, fields `temp, humi, light, motion, rain, dust, bat, rssi, load, error`).
- **PostgreSQL 16 (`localhost:5432`)**: Lưu 5 bảng quan hệ: `nodes` (node đã duyệt `approved` & hàng chờ `pending`), `node_controls` (cấu hình mong muốn để tự động `sync`), `control_logs` (nhật ký lệnh `SENT` / `ACKED` / `FAILED` / `TIMEOUT_QUEUED`), `network_links` (liên kết định tuyến) và `camera_media` (ảnh/video nhị phân `BYTEA`).

---

## 5. Định tuyến Cân bằng Tải (Dijkstra) & Hướng Mở rộng Thực tế

### 5.1. Hàm chi phí định tuyến Dijkstra (`backend/services/routingService.js`)

Hệ thống đánh giá tuyến truyền qua các node trung gian (`node_1`, `node_2`, `node_3`) về `gateway` bằng hàm chi phí đa mục tiêu:

$$
\text{Cost}(u \to v) = w_{\text{hop}}\cdot 1 + w_{\text{bat}}\left(1 - \frac{\text{Bat}_v}{100}\right) + w_{\text{rssi}}\left(1 - Q_{\text{RSSI}}\right) + w_{\text{load}}\cdot\frac{\text{Load}_v}{100} + P_{\text{lowBat}}
$$

- Trọng số: $w_{\text{hop}} = 1.0,\; w_{\text{bat}} = 2.0,\; w_{\text{rssi}} = 1.5,\; w_{\text{load}} = 1.0$.
- $Q_{\text{RSSI}} \in [0, 1]$ chuẩn hóa tuyến tính từ `[-100 dBm .. -30 dBm]`; cộng phạt $P_{\text{lowBat}} = 3.0$ khi $\text{Bat}_v < 20\%$.

### 5.2. Hướng mở rộng thực tế ngoài tuyến phố (ESP-NOW Multi-Hop)

```mermaid
flowchart LR
    N3["Cột đèn xa #3\n(Offline Leaf Node)"] -- "ESP-NOW (~30-40m/cột)" --> N2["Cột đèn giữa #2\n(Offline Relay Node)"]
    N3 -. "Nhảy cóc dự phòng\n(Tầm phủ 150-200m)" .-> N1
    N2 -- "ESP-NOW" --> N1["Cột đèn đầu tuyến #1\n(Node thường kiêm Gateway)"]
    N1 -- "Wi-Fi / 4G (Internet)" --> CLOUD["Adafruit IO & Backend Server"]
```

- Các cột đèn xa không cần Wi-Fi Internet trực tiếp, truyền gói tin nhị phân `< 48 bytes` qua **ESP-NOW** (tầm phủ `100–220 m` ngoài trời, hỗ trợ nhảy cóc khi 1 trụ mất điện) về trụ đầu tuyến kiêm Gateway, áp dụng 4 cơ chế chống lặp/trùng: bộ đệm `(srcNodeId, seqId)`, giới hạn `TTL`, truyền đích danh `Unicast Next-Hop` có MAC Auto-ACK và kiểm tra Idempotency tại máy chủ.

---

## 6. Hướng dẫn Cài đặt & Vận hành (Instructions)

### 6.1. Yêu cầu môi trường (Prerequisites)

- **Docker Desktop** (hỗ trợ `docker compose`) để chạy Backend, PostgreSQL và InfluxDB.
- **Node.js ≥ 18** (chỉ cần khi chạy chương trình mô phỏng `simulate-sensors.js` hoặc chạy backend không qua Docker).
- **PlatformIO** (extension trên VS Code hoặc CLI `pio`) để biên dịch và nạp firmware cho AI-Thinker ESP32-CAM.
- **Tài khoản Adafruit IO** (miễn phí) có sẵn `AIO_USERNAME` và `AIO_KEY`, kèm 2 feed trong nhóm `viewstreet`: `viewstreet.telemetry` và `viewstreet.control`.

---

### 6.2. Bước 1 — Cấu hình `.env` và Khởi chạy Máy chủ bằng Docker

1. Tạo file `.env` từ mẫu tại thư mục gốc dự án:
   ```powershell
   Copy-Item .env.example .env
   ```
2. Mở file `.env` và điền thông tin tài khoản Adafruit IO (và `ADMIN_TOKEN` nếu muốn đổi mật khẩu quản trị):
   ```env
   PORT=3000
   AIO_USERNAME=your_adafruit_username
   AIO_KEY=your_adafruit_aio_key
   ADMIN_TOKEN=viewstreet_admin_2026
   ```
3. Khởi chạy toàn bộ 3 container (`postgres`, `influxdb`, `web`):
   - **Cách nhanh (Windows):** nhấp đúp file **`start.bat`** (tự bật Docker Desktop, build, đợi `/api/health` sẵn sàng và tự mở trình duyệt).
   - **Cách dòng lệnh:**
     ```powershell
     docker compose up -d --build
     ```
4. **Mở cổng tường lửa Windows (nếu ESP32-CAM gửi ảnh trong cùng mạng LAN `http://<IP_LAN>:3000`):**
   ```powershell
   New-NetFirewallRule -DisplayName "ViewStreet Port 3000" -Direction Inbound -Protocol TCP -LocalPort 3000 -Action Allow
   ```
5. Truy cập các giao diện:
   - **Web Dashboard:** `http://localhost:3000` → nhập `ADMIN_TOKEN` mặc định **`viewstreet_admin_2026`** ở góc phải trên để có quyền duyệt node và điều khiển từ xa.
   - **InfluxDB UI:** `http://localhost:8086` (tài khoản `admin` / mật khẩu `viewstreet12345`).
   - **Xem log / Dừng hệ thống:**
     ```powershell
     docker compose logs -f web
     docker compose down
     ```

---

### 6.3. Bước 2 — Cấu hình, Biên dịch & Nạp Firmware ESP32-CAM

1. Tạo file cấu hình bí mật từ mẫu:
   ```powershell
   Copy-Item firmware/include/secrets.h.example firmware/include/secrets.h
   ```
2. Mở `firmware/include/secrets.h` và điền các thông số:
   - `WIFI_SSID` / `WIFI_PASSWORD` (cùng mạng Wi-Fi / Hotspot với máy chủ chạy Docker).
   - `AIO_USERNAME` / `AIO_KEY` (khớp với `.env` của máy chủ).
   - `BACKEND_URL` (ví dụ `http://192.168.1.100:3000` hoặc URL `https://...` nếu dùng Ngrok; nếu IP LAN thay đổi, ESP32-CAM tự dò qua Gateway IP hoặc mDNS).
   - `NODE_ID`: giữ `"AUTO"` để tự sinh từ địa chỉ MAC chip (ví dụ `node_98b78c`), hoặc đặt tên cố định.
3. Biên dịch, nạp firmware và mở Serial Monitor từ thư mục `firmware/`:
   ```powershell
   cd firmware
   pio run -t upload
   pio device monitor -b 115200 --rts 0 --dtr 0
   ```
4. **Duyệt thiết bị trên Web Dashboard:** Khi ESP32-CAM khởi động và gửi gói đầu tiên, thiết bị sẽ xuất hiện trong mục **Hàng chờ duyệt Node** → bấm **Duyệt** để hệ thống bắt đầu lưu dữ liệu và hiển thị camera.
5. **Lệnh kiểm tra phần cứng trực tiếp trên Serial Monitor (`115200 baud`):**
   - `STATUS` — In trạng thái Wi-Fi, MQTT, Server, Camera, `BH1750 (Lux)`, `DHT11 (°C, %RH)`, `PIR (0/1)` và `LED (%)`.
   - `SCAN` — Quét toàn bộ địa chỉ bus I2C (`0x01..0x7E`) trên `IO13/IO14`.
   - `CAPTURE` — Chụp và đẩy ngay 1 khung hình JPEG lên Web Server qua HTTP POST.
   - `TELEMETRY` — Đẩy ngay lập tức 1 gói dữ liệu cảm biến lên Adafruit IO qua MQTT.

---

### 6.4. Bước 3 — Chạy Chương trình Mô phỏng Cảm biến Đa Node (Tùy chọn)

Khi cần kiểm thử Dashboard, biểu đồ InfluxDB, phản hồi lệnh `ACK` hoặc sơ đồ định tuyến nhiều node mà không cần thêm phần cứng:

```powershell
# Cài thư viện Node.js (chỉ cần chạy lần đầu)
npm install

# Chạy nhanh bằng file .bat (mặc định mô phỏng node_98b78c)
.\simulate.bat

# Hoặc mô phỏng nhiều node cùng lúc
node simulate-sensors.js node_98b78c node_1 node_2

# Gửi 1 đợt dữ liệu duy nhất rồi thoát
node simulate-sensors.js --once
```

---

### 6.5. Khắc phục sự cố thường gặp (Troubleshooting)

| Vấn đề | Nguyên nhân & Cách xử lý |
| :--- | :--- |
| **ESP32-CAM không boot khi cắm nguồn độc lập** | Kiểm tra đã **rút dây nối `IO0–GND`** (hoặc tháo khỏi đế nạp bị kẹt nút boot) và không có dây cắm vào `IO12` / `IO16`. |
| **Lỗi nạp code qua cổng COM** | Giữ không quơ tay trước cảm biến PIR (`IO2`) trong 2 giây đầu lúc bắt đầu nạp để `IO2` giữ mức `LOW`. |
| **Dashboard không hiện hình Camera LAN** | Đảm bảo ESP32-CAM và máy tính chạy Docker cùng mạng Wi-Fi, đã mở **Windows Firewall cổng `3000`**, và node đã được bấm **Duyệt** trên Dashboard. |
| **Adafruit IO báo giới hạn tốc độ (Throttle)** | Tài khoản Free giới hạn `30 gói/phút`. Không chạy đồng thời quá nhiều node giả lập cùng lúc với chu kỳ ngắn (mặc định firmware đã giãn cách `6 s/gói`). |
| **Khung hình giật hoặc mạch tự reset trên nguồn USB** | Dùng cáp USB tốt / nguồn `5V–2A`; không tăng `STREET_LED_MAX_PWM` vượt quá `45/255` trong `firmware/include/config.h`. |
