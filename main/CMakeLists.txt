# The calibration console page is embedded in the app image when the console
# drive is on (OMEGA_STICK_CONSOLE_DRIVE, D27); the firmware copies it onto the
# `console` partition at boot. Off: nothing is embedded.
set(console_embed "")
if(CONFIG_OMEGA_STICK_CONSOLE_DRIVE)
  set(console_embed
      EMBED_FILES "${CMAKE_CURRENT_LIST_DIR}/../components/omega_calibration/web/calibration_console.html")
endif()

idf_component_register(
  SRC_DIRS "."
  INCLUDE_DIRS "."
  REQUIRES tmag5273 usb_device dispatcher logger i2c base_component freertos tinyusb qtpy hid-rp-mouse hid-rp omega_calibration omega_console_drive omega_control xac fatfs wear_levelling esp_partition
  ${console_embed}
)
littlefs_create_partition_image(littlefs ../files FLASH_IN_PROJECT)