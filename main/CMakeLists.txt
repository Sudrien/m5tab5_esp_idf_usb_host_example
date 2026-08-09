idf_component_register(SRCS "usb_host_example.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_i2c
                                usb
                                fatfs
                                vfs)
