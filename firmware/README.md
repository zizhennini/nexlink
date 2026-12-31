# NexLink ESP32-S3 v1.1.0

Use the NexLink OTA page on an ESP32-S3 already provisioned with the dual-slot layout. Keep power connected. This application image does not include bootloader, partition table or device settings.

- ESP-IDF 5.5.5, project version v1.1.0
- Image SHA-256 73719cbdc2446b5aa8c0fea03fafcf0c911d092aae5f0cab01cd5a3ae20b08f4
- Expected /api/status ELF digest 8619a939650ba96625b66ca8bdcf345228bc54107e1b5e6438289d0d990dfcc6

The TCP DAP service supports mixed read/write packets and posted DRW reads at nominal 250 and 500 kHz. The 100 kHz setting uses individual reads. Debug sessions temporarily disable Wi-Fi power saving and restore the prior setting on disconnect. Tested over Wi-Fi with a CW32F030C8T6 and MCU Workbench 0.4.0.
