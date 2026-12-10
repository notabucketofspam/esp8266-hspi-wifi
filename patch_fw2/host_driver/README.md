# Building ESP8089-SPI with `HSPI_SLAVE=1`

1. Copy `hspi_sif_esp.c` and apply `esp8089_hspi.patch` inside `~/ESP8089-SPI`:

```bash
cp hspi_sif_esp.c ~/ESP8089-SPI/
git -C ~/ESP8089-SPI apply esp8089_hspi.patch
```

2. Compile cleanly with `HSPI_SLAVE=1`:

```bash
make -C ~/ESP8089-SPI HSPI_SLAVE=1
```

## Notes
- `HSPI_SLAVE=1` defines `-DCONFIG_ESP_HSPI_SLAVE` and links `hspi_sif_esp.o` instead of `spi_sif_esp.o`.
- `esp_hspi_sif_init()` and `esp_hspi_sif_exit()` allocate/free the HSPI transport state during `esp_spi_probe()` / `esp_spi_remove()`.
- `esp_download_fw()` skips RAM firmware upload and polls `0x01` (`RD_STATUS`) for magic `0xA5` via `esp_hspi_wait_ready()`.
- All transfers under `sif_lock_bus()` use `spi_sync_locked()` so the kernel SPI controller mutex never deadlocks.
- `sif_spi_write_nosync()` splits `tx_aggr_buf` frames on `struct sip_hdr::len` boundaries into <= 1600-byte packets transmitted in 64-byte `0x02` (`WR_BUF`) chunks.
