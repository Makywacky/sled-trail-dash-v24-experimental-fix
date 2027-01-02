# V25 OTA bridge

Temporary recovery firmware for devices whose current phone page rejects update images larger than 1.8 MB.

1. From the existing V24 phone page, upload `sled_trail_dash_v25_bridge_update.bin`.
2. After it restarts, join Wi-Fi `TrailDash-Bridge` (password `sledtrail`).
3. Open `http://192.168.4.1`.
4. Upload `sled_trail_dash_v25_octal_update.bin` from the V25.0.1 release.
5. Wait for restart, then rejoin the normal TrailDash Wi-Fi.

This bridge is intentionally temporary and does not provide the normal dash display/GPS functions. It is built against the same 16 MB dual-slot OTA partition table used by the V25 firmware.
