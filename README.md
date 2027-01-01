# Sled Trail Dash V24 — Experimental Fix

This repository is the isolated workspace for the V24 Octal firmware experiment targeting the ESP32-S3 N16R8 (16 MB flash, 8 MB OPI PSRAM).

## Safety boundary

- The working V23 firmware in `Makywacky/sled-trail-dash` is the baseline and must remain unchanged.
- V24 changes belong only in this experimental repository.
- Build configuration and button-handling changes must be verified before producing installable binaries.

## V24 goals

- Make dashboard switching responsive.
- Fix reliable BOOT-button triple-tap detection for the hidden stats menu.
- Build for ESP32-S3 N16R8 with OPI PSRAM.

No firmware binary is provided until the source and build workflow compile successfully.
