# The Synopsys DWC2 USB OTG device driver that the STM32 (USB_OTG_FS) and the ESP32-S3 (USB OTG) share.
add_library(rtos_port_dwc2 INTERFACE)
target_include_directories(rtos_port_dwc2 INTERFACE include)
