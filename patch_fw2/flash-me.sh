#!/usr/bin/sh
esptool --chip esp8266 --port COM8 --baud 460800 write-flash --flash-mode dio --flash-freq 40m --flash-size 4MB 0x00000 ../patch_fw2/esp12f_hspi_fw.bin
