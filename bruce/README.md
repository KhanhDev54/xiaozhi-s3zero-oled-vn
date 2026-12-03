# Bruce cho ESP32-S3 Zero + OLED 0.96"

Bản firmware **[Bruce](https://github.com/pr3y/Bruce)** riêng cho mạch này, chạy song song với bản chatbot Xiaozhi
(nạp bản nào thì mạch chạy bản đó; muốn quay lại chatbot chỉ cần nạp lại firmware Xiaozhi).

Thư mục này chỉ chứa phần cấu hình board của mình. Mã nguồn Bruce được tải về lúc build
(GitHub Actions, workflow `build-zero-oled.yml`, job `bruce`), ghim ở commit
`2b6ba4d490bfcf94ce2574c6154537dbd5838c3d`.

## Dùng thế nào

1. Nạp file **"Bruce (WebUI, không dùng màn OLED)"** trên trang nạp web như các bản khác.
   Lần đầu nên tích "Xoá toàn bộ flash".
2. Mạch tự phát Wi-Fi **BruceNet**, mật khẩu **brucenet**.
3. Kết nối điện thoại/máy tính vào Wi-Fi đó, mở **http://172.0.0.1**, đăng nhập **admin / bruce**.
4. Màn OLED hiện sẵn tên Wi-Fi, mật khẩu, địa chỉ IP, tài khoản WebUI và thời gian chạy.

Có thể đổi Wi-Fi/mật khẩu trong WebUI. Nếu đã lưu một mạng Wi-Fi quen, mạch sẽ vào mạng đó
và OLED hiện IP mới.

## Tiếng Việt

Giao diện WebUI (nút, hộp thoại, quản lý file) được dịch sang tiếng Việt lúc build bằng
`webui_vi.py`. Menu bên trong Bruce (hiện trong khung **Điều khiển**) vẫn là tiếng Anh.

## Giới hạn

- Màn OLED **không hiển thị menu Bruce** (Bruce không có driver SSD1306, và giao diện của nó cần màn
  tối thiểu khoảng 128x128). OLED chỉ là màn trạng thái do `oled_status.cpp` vẽ.
- 3 nút bấm không dùng trong bản này, vì không có menu nào hiện ra để điều khiển.
- Loa MAX98357A và micro INMP441 chưa được nối vào Bruce.
- IR, Sub-GHz (CC1101), NRF24, RFID cần gắn module ngoài.
- Thẻ SD tắt mặc định (mạch không có khe SD). Nếu gắn module SD, bật lại chân trong Config > Set Device pins.

## Chân dành cho module ngoài

| Chức năng | Chân |
|---|---|
| IR TX / RX | GPIO13 / GPIO14 |
| RF một chân TX / RX | GPIO13 / GPIO14 |
| SPI (CC1101, NRF24, PN532; SD nếu gắn module) | SCK 15, MISO 16, MOSI 17, CS 18, GDO0/CE 14 |
| I2C (dùng chung với OLED) | SDA 8, SCL 9 |
| UART | RX 44, TX 43 |
| LED RGB trên bo | GPIO21 |

Tất cả đổi được lúc chạy trong Config > Set Device pins.

## Tệp

- `board/waveshare-esp32s3-zero-oled.ini`: môi trường PlatformIO (4MB flash, PSRAM quad, không màn hình).
- `board/interface.cpp`: khai báo chân, tự mở WebUI khi khởi động.
- `webui_vi.py`: bảng dịch WebUI sang tiếng Việt, chạy lúc build.
- `board/oled_status.cpp`, `oled_status.h`, `oled_font.h`: màn trạng thái trên OLED.

Bruce dùng giấy phép AGPL-3.0. Font 5x7 lấy từ Adafruit_GFX (BSD).
