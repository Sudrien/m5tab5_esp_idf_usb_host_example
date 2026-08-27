idf_component_register(SRCS "usb_host_example.c"
                            "sdcard_example.c"
                            "uac_example.c"
                            "fs_list.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_driver_i2c
                                esp_driver_sdmmc
                                sdmmc
                                usb
                                fatfs
                                vfs)
