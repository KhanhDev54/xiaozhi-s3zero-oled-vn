#!/usr/bin/env python3
"""Translate Bruce's WebUI (embedded_resources/web_interface) to Vietnamese.

Run at build time on the fetched Bruce source, before PlatformIO embeds the
files: python3 webui_vi.py <bruce-src>/embedded_resources/web_interface

Only visible text is replaced (HTML text nodes, title/placeholder/value
attributes, and exact JS string literals). Every entry must match at least
once, so a Bruce update that changes a string fails the build loudly instead
of leaving the UI half translated.
"""
import re
import sys
from pathlib import Path

# HTML text nodes: matched as >  text  < (whitespace kept).
HTML_TEXT = {
    "Serial Cmd": "Gõ lệnh",
    "Navigator": "Điều khiển",
    "Settings": "Cài đặt",
    "Log Out": "Đăng xuất",
    "Name": "Tên",
    "Size": "Cỡ",
    "Action": "Thao tác",
    "Uploading": "Đang tải lên",
    "Reboot": "Khởi động lại",
    "Close": "Đóng",
    "Navigator Shortcut": "Phím tắt điều khiển",
    "Shortcut": "Phím tắt",
    "Navigating = Arrow Keys": "Di chuyển = Phím mũi tên",
    "Back = Backspace": "Quay lại = Backspace",
    "OK = Enter": "Chọn = Enter",
    "Long Press = M": "Nhấn giữ = M",
    "Page Up = Page Up": "Trang trước = Page Up",
    "Page Down = Page Down": "Trang sau = Page Down",
    "Close Navigator = Escape": "Đóng điều khiển = Escape",
    "Reload Screen = R": "Tải lại màn hình = R",
    "Device Navigator": "Điều khiển thiết bị",
    "Reload After Navigate": "Tải lại sau mỗi lần bấm",
    "Auto Reload: 1s": "Tự tải lại: 1 giây",
    "Auto Reload: 2s": "Tự tải lại: 2 giây",
    "Auto Reload: 5s": "Tự tải lại: 5 giây",
    "Auto Reload: 10s": "Tự tải lại: 10 giây",
    "Change WebUI Credentials": "Đổi tài khoản WebUI",
    "Username": "Tên đăng nhập",
    "Password": "Mật khẩu",
    "Save": "Lưu",
    "Run": "Chạy",
    "Edit:": "Sửa:",
    "Info": "Thông tin",
    "⚠️ WiFi features will stop the WebUI after configuration":
        "⚠️ Các tính năng Wi-Fi sẽ tắt WebUI sau khi cấu hình",
}

# Attributes (title=, placeholder=, value=, aria-label=): exact value.
ATTRS = {
    "Refresh folder": "Tải lại thư mục",
    "Upload files to current folder": "Tải file lên thư mục này",
    "Upload folder to current folder": "Tải cả thư mục lên đây",
    "Create new file": "Tạo file mới",
    "Create new folder": "Tạo thư mục mới",
    "Run this file": "Chạy file này",
    "Download": "Tải về",
    "Rename": "Đổi tên",
    "Delete": "Xoá",
    "Back": "Quay lại",
    "Up": "Lên",
    "Down": "Xuống",
    "Left": "Trái",
    "Right": "Phải",
    "Select/OK": "Chọn",
    "Long Press": "Nhấn giữ",
    "Next Page": "Trang sau",
    "Previous Page": "Trang trước",
    "Login": "Đăng nhập",
}

# JS: exact substrings (string literals including their quotes).
JS = [
    ('"Loading..."', '"Đang tải..."'),
    ('"Rename Folder: "', '"Đổi tên thư mục: "'),
    ("`New Folder Name:`", "`Tên thư mục mới:`"),
    ('"Rename File: "', '"Đổi tên file: "'),
    ("`New File Name:`", "`Tên file mới:`"),
    ('action: "Rename"', 'action: "Đổi tên"'),
    ('title: "Create Folder"', 'title: "Tạo thư mục"'),
    ("`Folder Name:`", "`Tên thư mục:`"),
    ('action: "Create Folder"', 'action: "Tạo thư mục"'),
    ('title: "Create File"', 'title: "Tạo file"'),
    ("`File Name:`", "`Tên file:`"),
    ('action: "Create File"', 'action: "Tạo file"'),
    ('title: "Serial Command"', 'title: "Gõ lệnh"'),
    ("`Command:`", "`Lệnh:`"),
    ('action: "Run"', 'action: "Chạy"'),
    ('"Session expired or unauthorized. Would you like to go to the login page?"',
     '"Phiên đăng nhập đã hết hạn. Mở lại trang đăng nhập?"'),
    ('"Running command..."', '"Đang chạy lệnh..."'),
    ('"Failed to run command: "', '"Chạy lệnh thất bại: "'),
    ('"Failed to reload screen: "', '"Không tải lại được màn hình: "'),
    ('"Fetching system info..."', '"Đang lấy thông tin thiết bị..."'),
    ('"Saving..."', '"Đang lưu..."'),
    ('"Fetching content..."', '"Đang tải nội dung..."'),
    ("`Are you sure you want to DELETE ${file}?\\n\\nTHIS ACTION CANNOT BE UNDONE!`",
     "`Xoá ${file}?\\n\\nKHÔNG THỂ HOÀN TÁC!`"),
    ('"Deleting..."', '"Đang xoá..."'),
    ('"Filename cannot be empty."', '"Tên file không được để trống."'),
    ('"Renaming..."', '"Đang đổi tên..."'),
    ('"Creating Folder..."', '"Đang tạo thư mục..."'),
    ('"Creating File..."', '"Đang tạo file..."'),
    ('"Running Serial Command..."', '"Đang chạy lệnh..."'),
    ('"Username and password cannot be empty."', '"Tên đăng nhập và mật khẩu không được để trống."'),
    ('"Saving WiFi Credentials..."', '"Đang lưu tài khoản..."'),
    ('"Credentials saved successfully!"', '"Đã lưu tài khoản!"'),
    ('"Are you sure you want to REBOOT the device?"', '"Khởi động lại thiết bị?"'),
    ('"Rebooting..."', '"Đang khởi động lại..."'),
    ('"You have unsaved changes. Do you want to discard them?"', '"Có thay đổi chưa lưu. Bỏ các thay đổi này?"'),
]


def main(web_dir: Path) -> None:
    missing = []
    for name in ("index.html", "login.html"):
        p = web_dir / name
        s = p.read_text(encoding="utf-8")
        s = s.replace('<html lang="en"', '<html lang="vi"')
        for en, vi in HTML_TEXT.items():
            pat = re.compile(r">(\s*)" + re.escape(en) + r"(\s*)<")
            s, n = pat.subn(lambda m: ">" + m.group(1) + vi + m.group(2) + "<", s)
            if n:
                HTML_TEXT_HIT.add(en)
        for en, vi in ATTRS.items():
            pat = re.compile(r'((?:title|placeholder|value|aria-label)=")' + re.escape(en) + '"')
            s, n = pat.subn(lambda m: m.group(1) + vi + '"', s)
            if n:
                ATTR_HIT.add(en)
        p.write_text(s, encoding="utf-8")

    p = web_dir / "index.js"
    s = p.read_text(encoding="utf-8")
    for en, vi in JS:
        if en not in s:
            missing.append("index.js: " + en)
        s = s.replace(en, vi)
    p.write_text(s, encoding="utf-8")

    missing += ["html text: " + k for k in HTML_TEXT if k not in HTML_TEXT_HIT]
    missing += ["html attr: " + k for k in ATTRS if k not in ATTR_HIT]
    if missing:
        sys.exit("webui_vi: strings not found (Bruce changed?):\n  " + "\n  ".join(missing))
    print(f"webui_vi: translated {len(HTML_TEXT)} texts, {len(ATTRS)} attributes, {len(JS)} JS strings")


HTML_TEXT_HIT: set = set()
ATTR_HIT: set = set()

if __name__ == "__main__":
    main(Path(sys.argv[1]))
