Target: esp32s3, 32 MB Flash, 8 MB Octal PSRAM, ESP-IDF v5.2+.
BSP Reference: Reuse ../SenseCAP-Watcher-Firmware/components/sensecap-watcher via idf_component.yml override_path (or extract only pca9535, spd2010, es8311, knob, and sdcard drivers).
Strict Himax Ban: Do NOT include sscma_client, camera drivers, or Himax UART/SPI initialization. 
Explicitly drive EXP_Himax_EN (PCA9535 P13) LOW during board init and leave GPIO21 unasserted.   
Battery Latch: Immediately drive EXP_POWER_ON/OFF (PCA9535 P12) HIGH on boot so the device stays on when unplugged.   