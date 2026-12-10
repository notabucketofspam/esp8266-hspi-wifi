/*
 * Bidirectional 64-Byte Chunked HSPI Slave Transport Shim for eagle_fw2.elf
 *
 * Replaces SDIO/SLC (0x60000bxx, GPIO6-11) with HSPI Slave (SPI1 @ 0x60000100,
 * GPIO12=MISO, GPIO13=MOSI, GPIO14=SCLK, GPIO15=CS0, GPIO4=active-low OOB IRQ).
 *
 * Fits within 824 B free IRAM (0x4010fcc8..0x4010ffff) with zero .data/.rodata
 * bytes (preserving stock 3-segment 0xe9 image layout).
 */

#include <stdint.h>

#define IRAM_SHIM __attribute__((section(".iram.text")))
#define DEAD_ISR_SHIM __attribute__((section(".dead_isr.text")))
#define NOINLINE  __attribute__((noinline))

extern void fw2_sip_rx_ctrl_dispatch(void *desc);
extern void fw2_sip_tx_cb(void *desc, int seq);
extern uint32_t __shim_bss_start[];
extern uint32_t __shim_bss_end[];

#define LOAD_PTR(val) ({ void *_p = (void *)(uint32_t)(val); __asm__ volatile("" : "+r"(_p)); _p; })

#define rom_intr_unlock()           ((void (*)(void))LOAD_PTR(0x40000f80u))()
#define rom_xtos_set_vpri(v)        ((uint32_t (*)(uint32_t))LOAD_PTR(0x40000574u))(v)
#define rom_isr_attach(n, fn, arg)  ((void (*)(int, void (*)(void *), void *))LOAD_PTR(0x40000f88u))((n), (fn), (arg))
#define rom_isr_mask(m)             ((void (*)(uint32_t))LOAD_PTR(0x40000f98u))(m)
#define rom_isr_unmask(m)           ((void (*)(uint32_t))LOAD_PTR(0x40000fa8u))(m)
#define rom_memcpy(d, s, n)         ((void *(*)(void *, const void *, uint32_t))LOAD_PTR(0x400018b4u))((d), (s), (n))
#define rom_bzero(d, n)             ((void (*)(void *, uint32_t))LOAD_PTR(0x40002ae8u))((d), (n))
#define rom_sip_reclaim_tx(d, s, l) ((void (*)(void *, void *, int))LOAD_PTR(0x400052c0u))((d), (s), (l))
#define rom_sip_get_ptr()           ((uint32_t (*)(void))LOAD_PTR(0x400058a8u))()
#define rom_set_idle_cb(fn, a)      ((void (*)(void (*)(void *), void *))LOAD_PTR(0x40000dc0u))((fn), (a))

static inline uint32_t irq_save(void)
{
    uint32_t ps;
    __asm__ volatile("rsil %0, 15" : "=a"(ps));
    return ps;
}

static inline void irq_restore(uint32_t ps)
{
    __asm__ volatile("wsr %0, ps; rsync" :: "a"(ps));
}

#define ETS_SLC_INUM            1
#define ETS_SPI_INUM            2

#define HSPI_SLV_RD_BUF_DONE    (1u << 0)
#define HSPI_SLV_WR_BUF_DONE    (1u << 1)
#define HSPI_SLV_RAW_MASK       0x1fu
#define HSPI_SLV_CFG_VAL        ((1u << 30) | (1u << 29) | (1u << 28) | (0x1fu << 5))
#define OOB_GPIO_BIT            (1u << 4)
#define HSPI_MAGIC_READY        0xA5u

#define SHIM_MAX_PKT            1600u
#define SHIM_MAX_WORDS          (SHIM_MAX_PKT / 4u)
#define WDEV_RX_DESC_START      0x3fff25bcu
#define WDEV_RX_DESC_SPAN       (0x3fff3110u - WDEV_RX_DESC_START)

typedef struct lldesc_s {
    uint32_t word0;
    uint8_t *buf;
    struct lldesc_s *next;
} shim_lldesc_t;

typedef struct {
    shim_lldesc_t rx_desc;
    shim_lldesc_t evt_desc;
    uint32_t      tx_len[2];
    uint32_t      rx_off;
    uint32_t      rx_target;
    uint32_t      tx_chunk_off;
    uint32_t      tx_head_w;   /* 0 or SHIM_MAX_WORDS (400) */
    uint32_t      tx_tail_w;   /* 0 or SHIM_MAX_WORDS (400) */
    uint32_t      tx_cnt;
    uint32_t      rx_free;     /* 1 = ready for host write, 0 = busy */
    uint32_t      rx_seq;
    uint32_t      rx_ack;      /* 4-bit rolling per-chunk WR_BUF ACK */
    uint32_t      evt_seq;
    uint32_t      hb_cnt;
    uint32_t      hb_timer[6];
    uint32_t      evt_buf[32]; /* 128 B event staging buffer */
    uint32_t      rx_buf[SHIM_MAX_WORDS];      /* +0x0030: reachable in 1 imm instr */
    uint32_t      tx_buf[2 * SHIM_MAX_WORDS];
} shim_state_t;

static shim_state_t g_shim;

static IRAM_SHIM NOINLINE void copy16_words(volatile uint32_t *dst, const volatile uint32_t *src)
{
    for (uint32_t i = 0; i < 16u; i++) {
        dst[i] = src[i];
    }
}

static IRAM_SHIM NOINLINE void shim_sync_hw(shim_state_t *s)
{
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);
    uint32_t tx_len = s->tx_cnt ? s->tx_len[s->tx_head_w >> 8] : 0u;

    m[4] = (HSPI_MAGIC_READY << 24) | ((s->rx_ack & 0xfu) << 20) | (s->rx_free << 16) | tx_len;
    if (tx_len) {
        copy16_words(m + 16, &s->tx_buf[s->tx_head_w + (s->tx_chunk_off >> 2)]);
    }
    (m + 0x80)[tx_len ? 2 : 1] = OOB_GPIO_BIT;
}

/* HSPI Slave ISR (ETS_SPI_INUM = 2) */
void IRAM_SHIM shim_hspi_isr(void *arg)
{
    (void)arg;
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);
    uint32_t dport = *(volatile uint32_t *)LOAD_PTR(0x3ff00020u);

    if (dport & (1u << 4)) {
        m[0x4c] &= ~0x3ffu; /* Clear SPI0 (0x60000230) IRQ */
    }

    uint32_t st = m[12];
    if (!(st & HSPI_SLV_RAW_MASK)) {
        return;
    }
    m[12] = st & ~(0x1fu << 5);          /* Disable SPI1 slave IRQ enables [9:5] */
    m[12] |= (1u << 31);                 /* Pulse SPI_SYNC_RESET (BIT31) */
    m[12] &= ~0x1fu;                     /* Clear raw status bits [4:0] */
    __asm__ volatile("memw");

    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);

    if ((st & HSPI_SLV_WR_BUF_DONE) && s->rx_free) {
        s->rx_ack++;
        uint32_t off = s->rx_off;
        copy16_words(&s->rx_buf[off >> 2], m + 16);
        if (off == 0u) {
            s->rx_target = s->rx_buf[0] >> 16;
        }
        off += 64u;
        uint32_t tgt = s->rx_target;
        if (tgt - 1u >= SHIM_MAX_PKT) {
            off = 0u;
        } else if (off >= tgt) {
            off = 0u;
            s->rx_desc.word0 = SHIM_MAX_PKT | (tgt << 12) | (1u << 30);
            s->rx_desc.buf = (uint8_t *)s->rx_buf;
            if ((s->rx_buf[0] & 0x0fu) == 0u) {
                fw2_sip_rx_ctrl_dispatch(&s->rx_desc);
            } else {
                s->rx_free = 0u;
                fw2_sip_tx_cb(&s->rx_desc, (int)(s->rx_seq++));
            }
        }
        s->rx_off = off;
    }

    if ((st & HSPI_SLV_RD_BUF_DONE) && s->tx_cnt) {
        uint32_t off = s->tx_chunk_off + 64u;
        if (off >= s->tx_len[s->tx_head_w >> 8]) {
            s->tx_head_w ^= SHIM_MAX_WORDS;
            s->tx_cnt--;
            off = 0u;
        }
        s->tx_chunk_off = off;
    }

    shim_sync_hw(s);
    m[12] |= (0x1fu << 5);               /* Re-enable bits 9:5 (0x3e0) */
    m[0]  |= (1u << 18);                 /* Re-arm SPI_CMD.usr (BIT18) */
}

static void DEAD_ISR_SHIM shim_tick_isr(void *arg)
{
    (void)arg;
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    uint32_t cc, ir, ie;
    __asm__ volatile("rsr %0, ccount" : "=a"(cc));
    cc += 4000000u;
    __asm__ volatile("wsr %0, ccompare0; esync" :: "a"(cc));
    __asm__ volatile("rsr %0, interrupt" : "=a"(ir));
    __asm__ volatile("rsr %0, intenable" : "=a"(ie));
    m[24] = ++s->hb_cnt;
    m[25] = m[12];
    m[26] = *(volatile uint32_t *)LOAD_PTR(0x3ff00020u);
    m[27] = ir;
    m[28] = ie;
    m[29] = m[13];
}

static void IRAM_SHIM NOINLINE shim_irq_selftest(void)
{
    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);
    uint32_t start, ir;
    m[24] = 0xdead0001u;
    __asm__ volatile("rsr %0, ccount" : "=a"(start));
    start += 2000u;
    __asm__ volatile("wsr %0, ccompare0; esync" :: "a"(start));
    for (uint32_t i = 0; i < 5000u; i++) { __asm__ volatile(""); }
    __asm__ volatile("rsr %0, interrupt" : "=a"(ir));
    m[25] = ir;
}

/* Hook 1: Replaces stock slc_init (0x4010051c) */
void DEAD_ISR_SHIM shim_slc_init(void)
{
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    rom_bzero(s, sizeof(*s));
    s->rx_free = 1u;

    /* Populate DAT_3ffe88a0 (slc_info) and DAT_3ffe8898 (tx_hdr_len/flag) as stock 0x4010051c does */
    volatile uint32_t *slc_ptrs = (volatile uint32_t *)LOAD_PTR(0x3ffe8898u);
    uint32_t slc_info = rom_sip_get_ptr();
    slc_ptrs[0] = *(volatile uint32_t *)(slc_info + 0x30u);
    slc_ptrs[2] = slc_info;

    volatile uint32_t *m = (volatile uint32_t *)LOAD_PTR(0x60000100u);

    m[0x1cf] = m[0x1cf] & ~0x130u;     /* Ensure GPIO4 is FUNC_GPIO4 (0) */

    for (uint32_t i = 1u; i <= 4u; i++) {
        m[0x1c0 + i] = (m[0x1c0 + i] & ~0x130u) | 0xa0u;
    }

    uint32_t u = (1u << 18);
    uint32_t cfg = HSPI_SLV_CFG_VAL;
    m[2]  = 0u;                        /* SPI_CTRL: 0 */
    m[5]  = (u << 6);                  /* SPI_CTRL2: mosi_delay_num = 2 (1u << 24) */
    m[6]  = 0u;                        /* SPI_CLOCK (+0x18): 0 in slave mode */
    m[7]  = (3u << 30);                /* SPI_USER (+0x1c): usr_command=1, usr_addr=1, ck_i_edge=0 */
    m[8]  = (7u << 26) | (31u << 17) | (31u << 8); /* SPI_USER1: 8b addr, 32b mosi/miso */
    m[9]  = (7u << 28);                /* SPI_USER2: usr_command_bitlen = 7 (8b cmd) */
    m[11] = (u << 1) | (1u << 29);     /* SPI_PIN: slave_mode (BIT19) | SPI_IDLE_EDGE (BIT29, CPOL=1) */
    m[13] = (31u << 27) | (511u << 16) | (7u << 10) | (7u << 4);
    m[14] = 0u;                        /* SPI_SLAVE2: no dummy cycles */
    m[12] = cfg;                       /* Enter slave mode (cmd_define=0) */
    m[12] = cfg | (u << 13);           /* SLV_SYNC_RESET (BIT31) */
    m[12] = cfg;
    m[0]  = u;                         /* SPI_CMD: usr (BIT18) AFTER SLV_SYNC_RESET */

    shim_sync_hw(s);
    m[0x80 + 4] = OOB_GPIO_BIT;

    m[0x4c] &= ~0x3ffu; /* Disable/clear SPI0 (0x60000230) IRQ before unmasking shared ETS_SPI_INUM=2 */
    rom_isr_attach(ETS_SPI_INUM, shim_hspi_isr, (void *)0);
    rom_isr_attach(6, shim_tick_isr, (void *)0);
    uint32_t cc, ie;
    __asm__ volatile("rsr %0, ccount" : "=a"(cc));
    cc += 4000000u;
    __asm__ volatile("wsr %0, ccompare0; esync" :: "a"(cc));
    uint32_t mask = (1u << ETS_SPI_INUM) | (1u << 6);
    rom_isr_unmask(mask);
    __asm__ volatile("rsr %0, intenable" : "=a"(ie));
    if ((ie & mask) != mask) {
        rom_xtos_set_vpri(0xffffffffu);
        rom_intr_unlock();
        rom_isr_unmask(mask);
    }
}

/* Hook 5: Replaces ROM sip_alloc_to_host_evt (0x40005180 via 0x40100bcc) */
void *DEAD_ISR_SHIM shim_sip_alloc_evt(uint32_t body_len, uint32_t evt_id)
{
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    uint32_t total = 12u + body_len;
    s->evt_desc.word0 = total | (total << 12) | (1u << 30);
    s->evt_desc.buf = (uint8_t *)s->evt_buf;
    s->evt_desc.next = (shim_lldesc_t *)0;
    s->evt_buf[0] = ((evt_id & 0xffu) << 8) | (total << 16);
    s->evt_buf[1] = 0u;
    s->evt_buf[2] = s->evt_seq++;
    return &s->evt_desc;
}

/* Hook 2: Replaces stock slc_isr (0x401005e4) */
void IRAM_SHIM shim_slc_isr(void *arg)
{
    (void)arg;
}

/* Hook 3: Replaces Target->Host sip_send (0x40005808 via 0x40100b34) */
void IRAM_SHIM shim_sip_send(void *head_ptr, void *tail_ptr)
{
    (void)tail_ptr;
    shim_lldesc_t *head = (shim_lldesc_t *)head_ptr;
    uint32_t ps = irq_save();
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    shim_lldesc_t *d = head;
    shim_lldesc_t *last = head;
    uint32_t woff = s->tx_tail_w;
    uint8_t *dst = (uint8_t *)&s->tx_buf[woff];
    uint32_t rem = (s->tx_cnt < 2u) ? SHIM_MAX_PKT : 0u;
    uint32_t total = 0u;

    for (; d; d = d->next) {
        uint32_t dlen = (d->word0 >> 12) & 0xfffu;
        const uint8_t *src = d->buf;
        if (dlen == 0u && d == head && src) {
            dlen = ((const uint16_t *)src)[1];
        }
        if (dlen <= rem && src) {
            total += dlen;
            rem -= dlen;
            rom_memcpy(dst, src, dlen);
            dst += dlen;
        }
        last = d;
    }
    if (total) {
        s->tx_len[woff >> 8] = total;
        s->tx_tail_w = woff ^ SHIM_MAX_WORDS;
        if (++s->tx_cnt == 1u) {
            shim_sync_hw(s);
        }
    }

    if ((uint32_t)head - WDEV_RX_DESC_START < WDEV_RX_DESC_SPAN) {
        uint32_t slc_info = *(volatile uint32_t *)0x3ffe88a0u;
        (*(void (**)(void *, void *))(slc_info + 0x48u))(head, last);
    }
    irq_restore(ps);
    if (total == 12u) {
        shim_irq_selftest();
    }
}

/* Hook 4b: Reclaims HSPI RX slot when WDEV finishes TX (0x400052c0 via 0x40100984) */
void IRAM_SHIM shim_sip_reclaim(void *head_ptr, void *tail_ptr, int count)
{
    shim_state_t *s = (shim_state_t *)LOAD_PTR(&g_shim);
    if (head_ptr == (void *)&s->rx_desc) {
        uint32_t ps = irq_save();
        s->rx_free = 1u;
        shim_sync_hw(s);
        irq_restore(ps);
    } else {
        rom_sip_reclaim_tx(head_ptr, tail_ptr, count);
    }
}
