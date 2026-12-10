# HSPI Binary Patch Hook Map (`eagle_fw2.elf`)

Reference analysis for binary-patching stock `eagle_fw2.elf` to replace the SDIO/SLC (`0x60000bxx`, GPIO6–11) host transport with an HSPI slave (`0x60000200`, GPIO12–15) shim while keeping all RF, PHY, PLL, and 802.11 WDEV/MAC code 100% untouched.

All addresses, disassembly, and symbols below were verified directly against `eagle_fw2.elf` (`xtensa-lx106-elf-readelf`, `xtensa-lx106-elf-objdump`), `eagle_fw2.elf.c`, `fw_analysis_notes.md`, and `ESP8266_RTOS_SDK` (`rom_8266.ld`, `slc_register.h`, `spi_register.h`, `pin_mux_register.h`).

---

## 1. Exact Memory Map of Stock `eagle_fw2.elf`

`eagle_fw2.elf` is a 32-bit little-endian Xtensa ELF (`ET_EXEC`, `e_entry = 0x40100000`, 3 `PT_LOAD` program headers, `e_shnum = 0`).

### Load Segments & `.bss`

| Region | File Offset | VMA / PMA Start | End (Exclusive) | Size | Flags | Purpose |
| :--- | :---: | :---: | :---: | :---: | :---: | :--- |
| **IRAM (`.text` + literal pools)** | `0x000094` | `0x40100000` | `0x4010fcc8` | `0x0fcc8` (64,712 B) | `R E` | All stock firmware code + IRAM literals |
| **DRAM Seg 1 (`.data0`)** | `0x00fd5c` | `0x3ffe8000` | `0x3ffe83de` | `0x003de` (990 B) | `RW ` | PHY/PM/GPIO/OOB initialized globals & fn ptrs |
| **DRAM Seg 2 (`.data1`)** | `0x01013a` | `0x3ffe83e0` | `0x3ffe8894` | `0x004b4` (1,204 B) | `RW ` | Format strings & initialized tables |
| **`.bss` (`NOLOAD`)** | — | `0x3ffe8898` | `0x3fffb348` | `0x12ab0` (76,464 B) | `RW ` | Zeroed by `FUN_4010045c` (`0x4010045c..0x40100476`) |

### Available Memory for the HSPI C Shim

| Region | Start | End (Exclusive) | Size | Notes |
| :--- | :---: | :---: | :---: | :--- |
| **Free IRAM** | `0x4010fcc8` | `0x40110000` | `0x00338` (824 B) | Immediately after stock IRAM segment; 4-byte aligned at `0x4010fcc8`. |
| **Flash-Cached IROM (`.irom0.text`)** | `0x40200000+` | `0x40300000` | Flash-backed | See hardware ICache note below. |
| **Free DRAM (Safe Shim Data/BSS)** | `0x3fffb348` | `0x3fffc700` | `0x013b8` (5,048 B) | Strictly above stock `_bss_end` (`0x3fffb348`), so `FUN_4010045c` does NOT zero it; strictly below Mask ROM globals. |

> [!WARNING]
> **Hardware ICache vs IRAM (`0x40108000..0x4010ffff`) Caveat:**
> On ESP8266, `0x40108000..0x4010ffff` is the 32 KB SRAM bank multiplexed with the SPI flash instruction cache (`Cache_Read_Enable`). Stock `eagle_fw2.elf` uses IRAM up to `0x4010fcc8` with flash cache **disabled**. Enabling `Cache_Read_Enable` maps flash cache over `0x40108000..0x4010bfff` (16 KB) or `0x40108000..0x4010ffff` (32 KB), which would overlay stock `eagle_fw2` code. Therefore:
> - All active runtime/ISR shim code (`shim_slc_init`, `shim_slc_isr`, `shim_hspi_isr`, `shim_sip_tx`) should stay in `.iram.text` inside the **824 bytes (`0x338` B)** of free IRAM (`0x4010fcc8..0x4010ffff`).
> - `.irom0.text` (`0x40200000+`) is defined in `hspi_shim.ld` for flash-resident cold tables/experiments or future two-stage layouts, and `0x3fffb348..0x3fffc000` (`0xcb8` = 3,256 B, or up to `0x3fffc700` = 5,048 B) provides ample DRAM below Mask ROM data (`flashchip` at `0x3fffc714`, AES tables `0x3fffccf0..0x3fffd8ff`, `UartDev` at `0x3fffde10`, `DAT_3fffe1f8`/`0x3fffe1fc`, and stack growing down from `0x3ffffff0`).

---

## 2. The 4 SLC/SIP Touchpoints in `eagle_fw2.elf`

### Touchpoint 1: SLC Init Function (`FUN_4010051c` @ `0x4010051c..0x401005bc`)

- **C Signature:** `void slc_init(void)`
- **Call Site:** Called once from `FUN_4010045c` at `0x401004d9` (`call0 0x4010051c`), immediately after `FUN_40100920(0x20c)` (SIP init) and before `FUN_40100d94(0)` (`SIP_EVT_TARGET_ON`).
- **Behavior:**
  1. Calls `sip_get_ptr()` (`0x400058a8`), caches `*(slc_info + 0x30)` into `DAT_3ffe8898`.
  2. Enables `SLC_RX_EOF_MODE` (`bit 19`, `0x80000`) in `SLC_RX_DSCR_CONF` (`0x60000b5c`).
  3. Sets `SLC_FIFO_MAP_ENA` (`0xa0000`) in `SLC_BRIDGE_CONF` (`0x60000b44`).
  4. Attaches `0x401005e4` to `ETS_SLC_INUM` (`1`) via `ets_isr_attach(1, (void *)0x401005e4, 0)` (target loaded from literal `0x40100500`).
  5. If `DAT_3ffe800a != 0` (OOB strap detected from `SLC_HOST_CONF_W1` `0x60000b98` in `FUN_4010045c`), configures GPIO output enable/set from `DAT_3fffe1f8`/`DAT_3fffe1fc` and prints `"oob\n"`.
  6. Writes `0x2a84f9` to `SLC_INT_ENA` (`0x60000b0c`) and unmasks IRQ 1 via `ets_isr_unmask(2)`.
- **Literal Pool (`0x401004f4..0x40100518`):**
  - `0x401004f4`: `0x3ffe8898`, `0x401004f8`: `0x00080000`, `0x401004fc`: `0x000a0000`, **`0x40100500`: `0x401005e4`**, `0x40100504`: `0x3fffde00`, `0x40100508`: `0x3fffe100`, `0x4010050c`: `0x60000200`, `0x40100510`: `0x3ffe8460` (`"oob\n"`), **`0x40100514`: `0x002a84f9`** *(referenced ONLY at `0x4010059d` inside `0x4010051c`)*, `0x40100518`: `0x400058a8` (`sip_get_ptr`).
- **Disassembly (`0x4010051c..0x401005bc`):**
  ```asm
  4010051c:  f0c112    addi    a1, a1, -16
  4010051f:  0109      s32i.n  a0, a1, 0
  40100521:  fffd01    l32r    a0, 0x40100518      ; sip_get_ptr (0x400058a8)
  40100524:  0000c0    callx0  a0
  40100527:  fff361    l32r    a6, 0x401004f4      ; &DAT_3ffe8898
  4010052a:  c258      l32i.n  a5, a2, 48
  4010052c:  0659      s32i.n  a5, a6, 0
  4010052e:  fff241    l32r    a4, 0x401004f8      ; 0x00080000
  40100531:  fecf21    l32r    a2, 0x40100070      ; 0x60000a00
  ...
  40100555:  ffea31    l32r    a3, 0x40100500      ; 0x401005e4 (slc_isr)
  40100558:  516202    s32i    a0, a2, 0x144       ; SLC_BRIDGE_CONF
  4010055b:  040c      movi.n  a4, 0
  4010055d:  120c      movi.n  a2, 1               ; ETS_SLC_INUM = 1
  4010055f:  ff7a01    l32r    a0, 0x40100348      ; ets_isr_attach (0x40000f88)
  40100562:  0000c0    callx0  a0
  ...
  4010059d:  ffdd71    l32r    a7, 0x40100514      ; 0x002a84f9 (ONLY ref to 0x40100514)
  401005a6:  436672    s32i    a7, a6, 0x10c       ; SLC_INT_ENA = 0x2a84f9
  401005af:  220c      movi.n  a2, 2               ; BIT(ETS_SLC_INUM)
  401005b1:  ff6601    l32r    a0, 0x4010034c      ; ets_isr_unmask (0x40000fa8)
  401005b4:  0000c0    callx0  a0
  401005b7:  0108      l32i.n  a0, a1, 0
  401005b9:  10c112    addi    a1, a1, 16
  401005bc:  f00d      ret.n
  ```

---

### Touchpoint 2: SLC ISR (`LAB_401005e4` @ `0x401005e4..0x401007fc`)

- **C Signature:** `void slc_isr(void *arg)`
- **Registration:** Passed by pointer from literal `0x40100500` to `ets_isr_attach(1, ..., 0)` inside `FUN_4010051c`.
- **Behavior:**
  - Loops reading `SLC_INT_ST` (`0x60000b08`) until 0:
    - `0x20004` (`SLC_RX_EOF_INT_ST` bit 17 | `SLC_FRHOST_BIT2` bit 2): Target-to-Host DMA completion. Clears `0xff` in `SLC_HOST_INTR_CLR` (`0x60000bb0`), increments `tx_seq` byte (`DAT_3ffe889c`) and writes `SLC_INTVEC_TOHOST` (`0x60000b2c`), toggles OOB GPIO if `DAT_3ffe800a != 0`, clears `0x20004` in `SLC_INT_CLR` (`0x60000b10`), and invokes `slc_info->to_host_done_cb` (`*(slc_info + 0x14)(*(slc_info + 0x20))`).
    - `0x08000` (`SLC_TX_EOF_INT_ST` bit 15): Host-to-Target DMA completion. Clears bit 15 in `SLC_INT_CLR`, checks `SLC_TX_EOF_DES_ADDR` (`0x60000b4c`, `*(0x60000b4c + 8)`), invokes `slc_info->from_host_done_cb` (`*(slc_info + 0x18)(*(slc_info + 0x20))`), and sets `done = 1`.
    - `0x10000` (`SLC_RX_DONE_INT_ST` bit 16): Masks bit 16 in `SLC_INT_ENA` and clears in `SLC_INT_CLR`.
    - `BIT0 / BIT3 / BIT4 / BIT5 / BIT6 / BIT7`: Host-to-target software interrupts (OOB config/ack, `FUN_401002c4`, `FUN_4010bd4c(0xb)` / `FUN_4010bd4c(0xa)`).
    - `BIT19 / BIT21 / BIT10`: Fatal SLC descriptor/FIFO errors -> `ets_printf("%s %u", "app_main.c", line)` and spin.
  - On exit, if `done != 0`, calls `FUN_401094d0(2)`.
- **Literal Pool (`0x401005c0..0x401005e0`):**
  - `0x401005c0`: `0x00020004`, `0x401005c4`: `0x002804f9`, `0x401005c8`: `0x00020000`, `0x401005cc`: `0x00008000`, `0x401005d0`: `0xfffeffff`, `0x401005d4`: `0x020001ff`, `0x401005d8`: `0x3ffe8468`, `0x401005dc`: `0x3ffe8470`, **`0x401005e0`: `0x40004cf0`** (`gpio_input_get`, *referenced ONLY at `0x401006fa` inside `0x401005e4`*).
- **Disassembly (`0x401005e4..0x4010062a`, `0x401007be..0x401007d7`):**
  ```asm
  401005e4:  080c      movi.n  a8, 0
  401005e6:  e0c112    addi    a1, a1, -32
  401005e9:  11c9      s32i.n  a12, a1, 4
  401005eb:  0109      s32i.n  a0, a1, 0
  401005ed:  41f9      s32i.n  a15, a1, 16
  401005ef:  21d9      s32i.n  a13, a1, 8
  401005f1:  31e9      s32i.n  a14, a1, 12
  401005f3:  5189      s32i.n  a8, a1, 20
  401005f5:  fff2e1    l32r    a14, 0x401005c0     ; 0x00020004
  401005f8:  fe9ed1    l32r    a13, 0x40100070     ; 0x60000a00
  401005fb:  fff2f1    l32r    a15, 0x401005c4     ; 0x002804f9
  401005fe:  0020c0    memw
  40100601:  422dc2    l32i    a12, a13, 0x108     ; SLC_INT_ST
  40100604:  1b6c16    beqz    a12, 0x401007be
  ...
  401007be:  052182    l32i    a8, a1, 20
  401007c1:  005816    beqz    a8, 0x401007ca
  401007c4:  02a022    movi    a2, 2
  401007c7:  08d085    call0   0x401094d0
  401007ca:  ...       (restore a12..a15, a0, addi a1, a1, 32, ret.n)
  ```

---

### Touchpoint 3: SIP TX Enqueue / Data Callback (`LAB_40100988`) & Target-to-Host `sip_send` (`0x40005808`)

There are two complementary halves on the data/event path:

#### 3A. Host-to-Target Data TX Callback (`LAB_40100988` @ `0x40100988..0x40100b2d`)
- **C Signature:** `void sip_tx_data_cb(lldesc_t *desc, int seq)`
- **Registration:** Loaded from literal **`0x40100910`** inside `FUN_40100920` (`0x4010094c`) and passed to `sip_install_rx_data_cb` (`0x4000545c`). (From the 802.11 MAC perspective, this receives Host->Target TX frames and enqueues them into WDEV TX.)
- **Behavior:**
  1. Reads total SIP packet length from `desc->buf_ptr[2..3]` (LE16) and rounds up via `multofup(len, slc_info->block_align)` (`0x400031c0`).
  2. Allocates a 32-byte `pkt_desc` via `FUN_40106434(desc->buf_ptr)`. If `NULL`, reclaims via `sip_reclaim_tx_data_pkt(desc, seq, aligned_len)` (`0x400052c0`, literal `0x40100984`, *shared with `FUN_40109fb0` at `0x40109fcb`!*).
  3. Otherwise strips the 12-byte `sip_hdr`: `desc->buf_ptr += 12`, `desc->length -= 12` (`bits [23:12]` of `desc->word0`), sets `pkt_desc->len = orig_len - 12`, unpacks `sip_hdr` fields into `pkt_desc->ctrl` (`+0x1c`), reads WDEV clock `0x3ff20c00` (`FUN_4010d70c()`), sets AMPDU/QoS flags if `(sip_hdr[0] & 0xf) == 2`, and calls `FUN_40109d44(pkt_desc)` to enqueue into the 802.11 MAC TX queue.
- **Disassembly (`0x40100988..0x401009d7`):**
  ```asm
  40100988:  205330    or      a5, a3, a3          ; a5 = seq
  4010098b:  e0c112    addi    a1, a1, -32
  4010098e:  0161c2    s32i    a12, a1, 4
  40100991:  0461f2    s32i    a15, a1, 16
  40100994:  0109      s32i.n  a0, a1, 0
  40100996:  ffc531    l32r    a3, 0x401008ac      ; &DAT_3ffe88a0 (slc_info)
  40100999:  31e9      s32i.n  a14, a1, 12
  4010099b:  21d9      s32i.n  a13, a1, 8
  4010099d:  5159      s32i.n  a5, a1, 20
  4010099f:  02dd      mov.n   a13, a2             ; a13 = desc
  401009a1:  12e8      l32i.n  a14, a2, 4          ; a14 = desc->buf_ptr
  ...
  401009be:  05a745    call0   0x40106434          ; alloc pkt_desc
  ```

#### 3B. Target-to-Host Event & 802.11 RX Send Path (`sip_send` via literal `0x40100b34`)
When `eagle_fw2` sends SIP events or 802.11 RX frames **to the host**, ALL 5 senders call Mask ROM `sip_send` (`0x40005808`) exclusively via the single shared literal pool slot **`0x40100b34`**:
- `FUN_40100b38(pkt_desc_t *pkt)` (`0x40100b38`, calls `0x40100b34` at `0x40100baf`): forwards 802.11 RX frames (`sip_send(head, tail)`).
- `FUN_40100bd0(void)` (`0x40100bd0`, calls `0x40100b34` at `0x40100bef`): `SIP_EVT_TXIDLE` (`5`, 0 B payload).
- `FUN_40100c1c(int words, void *data)` (`0x40100c1c`, calls `0x40100b34` at `0x40100c4f`): `SIP_EVT_PROBE_REG_REPLY` (`0xc`, `0x34` B).
- `FUN_40100c5c(uint8_t *mac)` (`0x40100c5c`, calls `0x40100b34` at `0x40100cc7`): `SIP_EVT_BOOTUP` (`1`, `0x10` B).
- `FUN_40100d94(int evt_id)` (`0x40100d94`, calls `0x40100b34` at `0x40100da5`): `SIP_EVT_TARGET_ON` (`0`) / `SIP_EVT_SLEEP` (`0x14`).

**C Signature of `sip_send`:** `void sip_send(lldesc_t *head, lldesc_t *tail)` (note: `FUN_40100c1c`/`FUN_40100c5c` pass `a2 = desc`, `a3` implicit).

---

### Touchpoint 4: SIP RX Dispatch Path (`FUN_40100e10` @ `0x40100e10..0x40101400`)

- **C Signature:** `void sip_rx_ctrl_cb(lldesc_t *desc)`
- **Registration:** Loaded from literal **`0x40100904`** inside `FUN_40100920` (`0x40100932`) and passed to `sip_install_rx_ctrl_cb` (`0x4000544c`).
- **Behavior:**
  - Reads `uint8_t *buf = desc->buf_ptr` (`*(desc + 4)`).
  - Decodes 32-bit LE `cmdid = buf[4] | (buf[5]<<8) | (buf[6]<<16) | (buf[7]<<24)`.
  - Dispatches `cmdid`: `7` (`SIP_CMD_INIT` -> `FUN_40100358(buf + 12)`), `9` (keys), `10` (channel), `0xb` (BSS/aid/bcn), `0xd` (rate), `0xe` (AMPDU), `0x14` (reg/mem/STA probe), `0x16` (if add/chg/del), `0x17` (sta add/rm), `0x1b` (`27`, SLC credit flush -> `slc_add_credits` `0x400060ac` & `0x60000b34`).
- **Disassembly (`0x40100e10..0x40100e4f`):**
  ```asm
  40100e10:  90c112    addi    a1, a1, -112
  40100e13:  196102    s32i    a0, a1, 100
  40100e16:  1288      l32i.n  a8, a2, 4           ; a8 = desc->buf_ptr
  40100e18:  1a61c2    s32i    a12, a1, 104
  40100e1b:  070802    l8ui    a0, a8, 7
  ...
  40100e36:  200030    or      a0, a0, a3          ; a0 = cmdid
  40100e39:  f9c032    addi    a3, a0, -7
  40100e3c:  48a316    beqz    a3, 0x401012ca      ; cmd == 7 (SIP_CMD_INIT)
  ```

---

### Descriptor & Header Struct Layouts

#### 1. SLC Hardware DMA Descriptor (`lldesc_t`, 12 bytes — built by `0x40004f40`)
```c
typedef struct lldesc_s {
    uint32_t size   : 12; /* [11:0]  Buffer capacity in bytes */
    uint32_t length : 12; /* [23:12] Valid byte count (adjusted by -12 in sip_tx_cb) */
    uint32_t offset : 5;  /* [28:24] Reserved / offset */
    uint32_t sub_sof: 1;  /* [29]    0x20 in byte[3] */
    uint32_t eof    : 1;  /* [30]    0x40 in byte[3] (1 = end of packet) */
    uint32_t owner  : 1;  /* [31]    0x80 in byte[3] (1 = HW/DMA owns, 0 = SW owns) */
    uint8_t *buf;         /* +0x04   Data buffer pointer (starts at 12-byte sip_hdr) */
    struct lldesc_s *next;/* +0x08   Next descriptor in chain (NULL if last) */
} lldesc_t;
```

#### 2. 12-Byte SIP Header (`sip_hdr_t` at `desc->buf[0..11]`)
```c
typedef struct __attribute__((packed)) {
    uint8_t  fc[2];   /* +0x00: [3:0] pkt type (0=CMD, 1=EVT, 2=DATA), [7:4] flags */
    uint16_t len;     /* +0x02: Total SIP length (12 + payload) in LE */
    uint32_t cmd_evt; /* +0x04: cmdid (Host->Target CTRL) / evtid / TX ctrl[4..7,12..13] */
    uint32_t seq;     /* +0x08: SIP sequence number */
} sip_hdr_t;
```

#### 3. 32-Byte Software Packet Wrapper (`pkt_desc_t` — `FUN_40106434`, `FUN_40100b38`, `LAB_40100988`)
```c
typedef struct pkt_desc_s {
    lldesc_t *head;          /* +0x00: First DMA descriptor */
    lldesc_t *tail;          /* +0x04: Last DMA descriptor */
    uint32_t  nbufs;         /* +0x08: Descriptor count (low 16 bits) */
    uint8_t  *buf;           /* +0x0c: Original buffer base pointer */
    uint16_t  len;           /* +0x10: Payload length (total_len - 12) */
    uint16_t  pad12;         /* +0x12 */
    uint32_t  wdev_ts;       /* +0x14: WDEV timestamp / flags (from FUN_4010d70c) */
    struct pkt_desc_s *next; /* +0x18: Freelist / MAC queue next */
    uint8_t  *ctrl;          /* +0x1c: 24-byte WDEV TX/RX control block */
} pkt_desc_t;
```

---

## 3. Trampoline & Hook Strategy

### Xtensa LX106 `call0` ABI Constraint
In Xtensa `call0` ABI, **`a0` holds the return address** on function entry (`a2..a7` hold up to 6 arguments, `a1` is SP, `a12..a15` are callee-saved). An entry trampoline **MUST NOT clobber `a0`**. **`a9`** (along with `a8`, `a10`, `a11`) is a caller-saved scratch register guaranteed unused for arguments or return address on entry.

Also, Xtensa `l32r at, lit` uses a **negative** 16-bit word offset (`-262144..-4` bytes relative to `(PC + 3) & ~3`), so the 4-byte aligned literal must sit **before** the `l32r` instruction.

### Hook Method by Touchpoint

| Hook Site | Target Shim | Strategy | Patch Details (Address & Bytes) |
| :--- | :--- | :--- | :--- |
| **1. `slc_init` (`0x4010051c`)** | `shim_slc_init` | **6-byte `l32r` + `jx` trampoline** | `0x40100514` (4-byte aligned dead literal from `slc_init`): write `(uint32_t)&shim_slc_init` (4 B).<br>`0x4010051c`: `91 fe ff a0 09 00` (`l32r a9, 0x40100514; jx a9`, 6 B). |
| **2. `slc_isr` (`0x401005e4`)** | `shim_slc_isr` | **Pointer literal + 6-byte `l32r` + `jx` trampoline** | `0x40100500` (`ets_isr_attach` literal in `slc_init`): write `(uint32_t)&shim_slc_isr` (4 B).<br>`0x401005e0` (4-byte aligned dead literal from `slc_isr`): write `(uint32_t)&shim_slc_isr` (4 B).<br>`0x401005e4`: `91 ff ff a0 09 00` (`l32r a9, 0x401005e0; jx a9`, 6 B). |
| **3. `sip_tx_cb` (`0x40100988`)** | `shim_sip_tx` | **4-byte IRAM literal pointer patch** *(preserves `0x40100988`)* | `0x40100910` (`sip_install_rx_data_cb` literal in `FUN_40100920`, ONLY ref at `0x4010094c`): write `(uint32_t)&shim_sip_tx` (4 B).<br>*(Optional fallback if direct-entry trampoline desired: 14-byte self-contained trampoline at `0x40100988`: `06 01 00 00 <target32> 91 ff ff a0 09 00` = `j +8; .align 4; .word target; l32r a9, .-4; jx a9`. Do NOT touch `0x40100984`, which is shared with `FUN_40109fb0`.)* |
| **4a. `sip_rx_ctrl_cb` (`0x40100e10`)** | `shim_sip_rx_ctrl` *(future)* | **4-byte IRAM literal pointer patch** *(preserves `0x40100e10`)* | `0x40100904` (`sip_install_rx_ctrl_cb` literal in `FUN_40100920`, ONLY ref at `0x40100932`): write `(uint32_t)&shim_sip_rx_ctrl` (4 B). Kept stock in initial skeleton so `FUN_40100e10` runs untouched once HSPI feeds descriptors. |
| **4b. `sip_send` (`0x40005808`)** | `shim_sip_send` *(future)* | **4-byte IRAM literal pointer patch** *(single bottleneck for all 5 T->H senders)* | `0x40100b34` (shared `l32r` target for `0x40100b38`, `0x40100bd0`, `0x40100c1c`, `0x40100c5c`, `0x40100d94`): write `(uint32_t)&shim_sip_send` (4 B) when replacing Target->Host SLC DMA with HSPI MISO queueing. |
