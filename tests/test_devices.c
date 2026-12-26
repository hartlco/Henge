#include "harness.h"
#include "scroll_memory.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "exception.h"
#include "pvg_lite.h"
#include "sysreg.h"
#include "vmapple.h"

DECLARE_PROGRAM(p_timer_irq);
DECLARE_PROGRAM(p_unmask_irq);
DECLARE_PROGRAM(p_unmask_fiq);
DECLARE_PROGRAM(p_elapsed_timer);
DECLARE_PROGRAM(p_timer_poll);
DECLARE_PROGRAM(p_timer_wfe);
DECLARE_PROGRAM(p_isr_poll_wait);
DECLARE_PROGRAM(p_wfe_stream);
DECLARE_PROGRAM(p_uart);
extern const char devices_programs_begin[], devices_programs_finish[];

/* HV_TEST_WORK, or the system temporary directory: two small disk images go there. */
static const char *work_dir(void) {
    const char *w = getenv("HV_TEST_WORK");
    if (w && *w) return w;
    w = getenv("TMPDIR");
    return w && *w ? w : "/tmp";
}
#define RAM_SIZE (384ull << 20)

static HvMachine m;
static HvCpu cpu;
static HvVmapple board;
static int checks, failures;

static void check(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  FAIL %s: %llx, expected %llx\n", what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

/* A key for a keyboard the Mac suspended (its port in U3, as through guest sleep) signals remote wakeup: the port
   goes to Resume with a link change. Halted, the controller only latches it (no event ring here). */
static void test_xhci_remote_wake(void) {
    HvXhci *x = board.usb;
    uint32_t saved[HV_XHCI_PORTS], cmd = x->usbcmd;
    memcpy(saved, x->portsc, sizeof saved);
    x->usbcmd = 0;
    for (int p = 0; p < HV_XHCI_PORTS; p++) x->portsc[p] = 1u << 9 | 1u | 3u << 5; /* powered, connected, U3 */
    hv_xhci_poll(x);
    check("xhci: a suspended keyboard with no input stays in U3", x->portsc[0] >> 5 & 0xf, 3);
    uint64_t taken = hv_xhci_keys_delivered(x);
    hv_xhci_key(x, 0x6f, 1);
    hv_xhci_key(x, 0x6f, 0);
    hv_xhci_poll(x);
    check("xhci: a key for it moves its port to Resume", x->portsc[0] >> 5 & 0xf, 15);
    check("xhci: with a port link change", x->portsc[0] >> 22 & 1, 1);
    check("xhci: the trackpad's port stays in U3", x->portsc[1] >> 5 & 0xf, 3);
    check("xhci: the pointer's port stays in U3", x->portsc[2] >> 5 & 0xf, 3);
    check("xhci: no report taken while the port resumes", hv_xhci_keys_delivered(x), taken);
    hv_xhci_poll(x);
    check("xhci: no second wakeup while resuming", x->portsc[0] >> 5 & 0xf, 15);
    pthread_mutex_lock(&x->mu);
    x->rhead = x->rtail;
    pthread_mutex_unlock(&x->mu);
    memcpy(x->portsc, saved, sizeof saved);
    x->usbcmd = cmd;
}

static void test_input_release(void) {
    HvXhci *x = board.usb;
    for (unsigned i = 0; i < HV_XHCI_REPORTS - 1; i++) hv_xhci_key(x, 4, !(i & 1));
    hv_xhci_key(x, 0xe3, 1);
    hv_xhci_key(x, 4, 0);
    hv_xhci_key(x, 0xe3, 0);
    check("keyboard stays bounded", x->rtail - x->rhead, HV_XHCI_REPORTS);
    const uint8_t *keys = x->reports[(x->rtail - 1) % HV_XHCI_REPORTS];
    check("saturated keyboard releases modifier and key", keys[0] | keys[2], 0);
    x->rhead = x->rtail;

    hv_xhci_touch(x, 1, 0, 100, 100, 100);
    for (unsigned i = 1; i <= HV_TP_REPORTS; i++) {
        hv_xhci_touch(x, 1, 1, 100 + i, 100, 100 + i);
        hv_xhci_touch_frame(x, 100 + i);
    }
    hv_xhci_touch(x, 1, 2, 0, 0, 200);
    check("trackpad stays bounded", x->tp_rtail - x->tp_rhead, HV_TP_REPORTS);
    check("saturated trackpad stops", x->tp_reports[(x->tp_rtail - 2) % HV_TP_REPORTS][15] >> 5, 7);
    check("saturated trackpad lifts", x->tp_rlen[(x->tp_rtail - 1) % HV_TP_REPORTS], 12);
    x->tp_rhead = x->tp_rtail;
    for (int i = 0; i < 7; i++) hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 210 + i);
    hv_xhci_scroll_pair(x, 14, 2, 2000, 3100, 1000, 220);
    check("repeated landing leaves no fingers", x->tp_rlen[(x->tp_rtail - 1) % HV_TP_REPORTS], 12);

    x->tp_ts = UINT32_MAX - 2;
    hv_xhci_touch(x, 1, 0, 100, 100, 8);
    check("trackpad timestamps follow sample clock across wrap", x->tp_ts, 8);
    hv_xhci_touch_button(x, 1);
    hv_xhci_key(x, 0xe1, 1);
    hv_xhci_key(x, 5, 1);
    hv_xhci_release_all(x);
    check("pause releases pressed trackpad", x->tp_button, 0);
    check("pause lifts all contacts", x->tp_rlen[(x->tp_rtail - 1) % HV_TP_REPORTS], 12);
    keys = x->reports[(x->rtail - 1) % HV_XHCI_REPORTS];
    check("pause releases held keys", keys[0] | keys[2], 0);
    x->rhead = x->rtail;
    x->tp_rhead = x->tp_rtail;
    x->tp_ts = 0;
}

static void test_scroll_pair(void) {
    HvXhci *x = board.usb;
    hv_xhci_touch(x, 1, 0, 500, 500, 100); /* touchscreen contact throughout the scroll */
    uint32_t first = x->tp_rtail;
    hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 110);
    hv_xhci_scroll_pair(x, 14, 1, 2050, 3150, 1030, 118);
    hv_xhci_scroll_pair(x, 14, 2, 2050, 3150, 1030, 126);
    check("paired contact report count", x->tp_rtail - first, 4);
    for (unsigned i = 0; i < 4; i++) {
        unsigned slot = (first + i) % HV_TP_REPORTS;
        const uint8_t *r = x->tp_reports[slot];
        check("touchscreen finger present", r[20] & 15, 1);
        check("both scroll fingers together", x->tp_rlen[slot], i == 3 ? 21 : 39);
        if (i < 3) {
            check("left scroll id", r[29] & 15, 14);
            check("right scroll id", r[38] & 15, 15);
            check("left scroll state", r[24] >> 5, i == 2 ? 7 : 4);
            check("right scroll state", r[33] >> 5, i == 2 ? 7 : 4);
        }
    }
    hv_xhci_touch(x, 1, 2, 0, 0, 130);

    /* While the guest is busy, a long swipe leaves the landing, two positions
       and both lift reports. The next contact must not overwrite that lift. */
    x->tp_rhead = x->tp_rtail;
    first = x->tp_rtail;
    hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 200);
    for (int i = 1; i <= 120; i++)
        hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1000 + i, 200 + 8 * i);
    hv_xhci_scroll_pair(x, 14, 2, 2000, 3100, 1120, 1170);
    hv_xhci_scroll_pair(x, 12, 0, 1000, 2100, 2000, 1200);
    check("queued scroll backlog and transitions", x->tp_rtail - first, 6);
    const uint32_t stamps[] = {200, 208, 1160, 1170, 1171, 1200};
    for (unsigned i = 0; i < 6; i++) {
        const uint8_t *r = x->tp_reports[(first + i) % HV_TP_REPORTS];
        check("scroll backlog timestamps", (r[9] >> 3) | r[10] << 5 | r[11] << 13, stamps[i]);
    }
    check("scroll backlog keeps lift", x->tp_reports[(first + 3) % HV_TP_REPORTS][15] >> 5, 7);
    check("scroll backlog keeps empty report", x->tp_rlen[(first + 4) % HV_TP_REPORTS], 12);
    check("scroll backlog keeps new contact", x->tp_reports[(first + 5) % HV_TP_REPORTS][20] & 15, 12);
    /* A touchscreen contact change is also a boundary between coalescible moves. */
    hv_xhci_touch(x, 1, 0, 500, 500, 1210);
    hv_xhci_scroll_pair(x, 12, 1, 1010, 2110, 2020, 1220);
    hv_xhci_scroll_pair(x, 12, 1, 1020, 2120, 2030, 1230);
    hv_xhci_touch(x, 1, 2, 500, 500, 1240);
    hv_xhci_scroll_pair(x, 12, 1, 1030, 2130, 2040, 1250);
    check("touchscreen lifecycle splits queued motion", x->tp_rtail - first, 12);
    check("touchscreen release delivered", x->tp_reports[(first + 9) % HV_TP_REPORTS][33] >> 5, 7);
    hv_xhci_scroll_pair(x, 12, 2, 1030, 2130, 2040, 1260);
    x->tp_rhead = x->tp_rtail;

    /* A busy guest must still see the end of motion, then a pause in place.
       Coalescing all three into one position makes the release look fast. */
    first = x->tp_rtail;
    hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 1300);
    hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1080, 1308);
    hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1160, 1316);
    hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1240, 1324);
    hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1240, 1374);
    hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1240, 1394);
    hv_xhci_scroll_pair(x, 14, 2, 2000, 3100, 1240, 1404);
    const uint32_t paused[] = {1300, 1308, 1324, 1374, 1394, 1404, 1405};
    check("queued scroll preserves pause", x->tp_rtail - first, 7);
    for (unsigned i = 0; i < 7; i++) {
        const uint8_t *r = x->tp_reports[(first + i) % HV_TP_REPORTS];
        check("paused scroll timestamps", (r[9] >> 3) | r[10] << 5 | r[11] << 13, paused[i]);
    }
    x->tp_rhead = x->tp_rtail;
}

static uint32_t rd32(uint64_t pa) {
    uint32_t v = 0;
    hv_phys_read(&m, pa, &v, 4);
    return v;
}
static uint16_t rd16(uint64_t pa) {
    uint16_t v = 0;
    hv_phys_read(&m, pa, &v, sizeof v);
    return v;
}
static uint8_t rd8(uint64_t pa) {
    uint8_t v = 0;
    hv_phys_read(&m, pa, &v, 1);
    return v;
}
static void wr32(uint64_t pa, uint32_t v) { hv_phys_write(&m, pa, &v, 4); }
static void wr16(uint64_t pa, uint16_t v) { hv_phys_write(&m, pa, &v, 2); }
static void wr8(uint64_t pa, uint8_t v) { hv_phys_write(&m, pa, &v, 1); }
static void wr64(uint64_t pa, uint64_t v) { hv_phys_write(&m, pa, &v, 8); }
static uint8_t *ram(uint64_t pa) { return hv_phys_ptr(&m, pa, 1); }

/* A port reset reads PR set for 10 ms, then ends with the port enabled in U0 and one port event. A full event ring
   takes an Event Ring Full Error in its last free slot and nothing more until the driver moves ERDP. */
static void test_xhci_port_reset(void) {
    HvXhci *x = board.usb;
    struct HvXhciIntr saved_intr = x->intr[0];
    uint32_t saved_port = x->portsc[0];
    uint64_t seg = VMAPPLE_MEM + 0x5000000, erst = seg + 0x1000;
    memset(ram(seg), 0, 4 * 16);
    wr64(erst, seg);
    wr64(erst + 8, 4); /* a four-TRB segment */
    x->intr[0] = (struct HvXhciIntr){.erstsz = 1, .erstba = erst, .erdp = seg, .seg_base = seg, .seg_size = 4, .pcs = 1};
    const uint64_t portsc = 0x440;
    x->portsc[0] = 1u << 9 | 1u | 1u << 10 | 7u << 5; /* powered, connected, full speed, Polling */
    x->pci.bar_write(&x->pci, 0, portsc, 1u << 9 | 1u << 4, 4);
    uint32_t s = (uint32_t)x->pci.bar_read(&x->pci, 0, portsc, 4);
    check("xhci: a port reset reads PR set at first", s >> 4 & 1, 1);
    check("xhci: with no reset change yet", s >> 21 & 1, 0);
    check("xhci: no event yet", rd32(seg + 12) & 1, 0);
    usleep(12000);
    s = (uint32_t)x->pci.bar_read(&x->pci, 0, portsc, 4);
    check("xhci: 10 ms later the reset has ended", s >> 4 & 1, 0);
    check("xhci: the port is enabled", s >> 1 & 1, 1);
    check("xhci: in U0", s >> 5 & 0xf, 0);
    check("xhci: with the reset change", s >> 21 & 1, 1);
    check("xhci: and one port status event", rd32(seg + 12) >> 10 & 0x3f, 34);
    check("xhci: for port 1", rd8(seg + 3), 1);
    x->pci.bar_read(&x->pci, 0, portsc, 4);
    check("xhci: only one", rd32(seg + 16 + 12) & 1, 0);
    /* Two more events fill the four-TRB ring: the second of them becomes the Event Ring Full Error. */
    x->pci.bar_write(&x->pci, 0, portsc, 0, 4); /* power off: an event */
    x->pci.bar_write(&x->pci, 0, portsc, 1u << 9, 4); /* power on: the ring is full */
    check("xhci: the second port event is written", rd32(seg + 16 + 12) >> 10 & 0x3f, 34);
    check("xhci: the last free slot takes Event Ring Full", rd32(seg + 32 + 12) >> 10 & 0x3f, 37);
    check("xhci: with its completion code", rd32(seg + 32 + 8) >> 24, 21);
    x->pci.bar_write(&x->pci, 0, portsc, 0, 4);
    check("xhci: a full ring takes nothing more", rd32(seg + 48 + 12) & 1, 0);
    check("xhci: and the driver's next TRB is untouched", rd32(seg + 12) >> 10 & 0x3f, 34);
    x->intr[0].erdp = seg + 48; /* the driver read three */
    x->pci.bar_write(&x->pci, 0, portsc, 1u << 9, 4);
    check("xhci: once the driver reads on, events go in again", rd32(seg + 48 + 12) >> 10 & 0x3f, 34);
    x->intr[0] = saved_intr;
    x->portsc[0] = saved_port;
}

#define ICC(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))
#define ICC_IAR1 ICC(3, 0, 12, 12, 0)
#define ICC_EOIR1 ICC(3, 0, 12, 12, 1)
#define ICC_PMR ICC(3, 0, 4, 6, 0)
#define ICC_IGRPEN1 ICC(3, 0, 12, 12, 7)
#define ICC_SGI1R ICC(3, 0, 12, 11, 5)

static void test_gic(void) {
    HvGic *g = board.gic;
    check("GICD_TYPER ITLines", rd32(VMAPPLE_GIC_DIST + 4) & 0x1f, HV_GIC_NUM_IRQS / 32 - 1);
    check("GICD_PIDR2 arch rev", (rd32(VMAPPLE_GIC_DIST + 0xffe8) >> 4) & 0xf, 3);
    check("GICR_TYPER Last", (rd32(VMAPPLE_GIC_REDIST + 8) >> 4) & 1, 1);
    check("GICR_WAKER asleep at reset", rd32(VMAPPLE_GIC_REDIST + 0x14), 6);
    wr32(VMAPPLE_GIC_DIST, 3);
    wr32(VMAPPLE_GIC_REDIST + 0x14, 0);
    check("GICR_WAKER awake", rd32(VMAPPLE_GIC_REDIST + 0x14), 0);
    m.icc_write(&m, &cpu, ICC_PMR, 0xff);
    m.icc_write(&m, &cpu, ICC_IGRPEN1, 1);

    /* SPI 33 (UART), level, group 1, priority 0x80 */
    wr32(VMAPPLE_GIC_DIST + 0x84, 1u << 1);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 1);
    wr8(VMAPPLE_GIC_DIST + 0x400 + 33, 0x80);
    check("ISENABLER1 reads back", rd32(VMAPPLE_GIC_DIST + 0x104) & 2, 2);
    hv_gicv3_set_irq(g, 33, 1);
    check("level SPI raises IRQ", m.percpu[0].irq_line, 1);
    check("ISPENDR1 shows it", (rd32(VMAPPLE_GIC_DIST + 0x204) >> 1) & 1, 1);
    check("IAR1 = 33", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    check("active: line drops", m.percpu[0].irq_line, 0);
    check("nothing else pending", m.icc_read(&m, &cpu, ICC_IAR1), 1023);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    check("still-high level re-pends after EOI", m.percpu[0].irq_line, 1);
    hv_gicv3_set_irq(g, 33, 0);
    check("level low: no IRQ", m.percpu[0].irq_line, 0);

    /* PMR masks; a higher-priority interrupt preempts a running one. */
    wr32(VMAPPLE_GIC_DIST + 0x84, 3u << 1);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 2);
    wr8(VMAPPLE_GIC_DIST + 0x400 + 34, 0x40);
    m.icc_write(&m, &cpu, ICC_PMR, 0x80);
    hv_gicv3_set_irq(g, 33, 1);
    check("priority 0x80 masked by PMR 0x80", m.percpu[0].irq_line, 0);
    m.icc_write(&m, &cpu, ICC_PMR, 0xff);
    check("unmasked", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    hv_gicv3_set_irq(g, 34, 1);
    check("higher priority preempts", m.percpu[0].irq_line, 1);
    check("IAR1 = 34", m.icc_read(&m, &cpu, ICC_IAR1), 34);
    m.icc_write(&m, &cpu, ICC_EOIR1, 34);
    hv_gicv3_set_irq(g, 34, 0);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    hv_gicv3_set_irq(g, 33, 0);

    /* Edge SPI: one pulse, one interrupt. */
    wr32(VMAPPLE_GIC_DIST + 0xc08, 2u << 2);  /* ICFGR2: INTID 33 edge */
    hv_gicv3_set_irq(g, 33, 1);
    hv_gicv3_set_irq(g, 33, 0);
    check("edge latched", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    check("edge consumed", m.percpu[0].irq_line, 0);
    wr32(VMAPPLE_GIC_DIST + 0xc08, 0);

    /* SGI 5 to ourselves (redistributor bank) */
    wr32(VMAPPLE_GIC_REDIST + 0x10000 + 0x80, 1u << 5);
    wr32(VMAPPLE_GIC_REDIST + 0x10000 + 0x100, 1u << 5);
    m.icc_write(&m, &cpu, ICC_SGI1R, 5ull << 24 | 1);
    check("SGI to self", m.icc_read(&m, &cpu, ICC_IAR1), 5);
    m.icc_write(&m, &cpu, ICC_EOIR1, 5);
    check("ICENABLER1 clears", (wr32(VMAPPLE_GIC_DIST + 0x184, 6), rd32(VMAPPLE_GIC_DIST + 0x104) & 6), 0);
}

static int make_disk(const char *path, uint64_t size, uint8_t salt) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    static uint8_t buf[4096];
    for (uint64_t off = 0; off < size; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)((off + i) / 512 * 7 + i + salt);
        if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) return -1;
    }
    close(fd);
    return 0;
}

static void test_simple_devices(void) {
    /* cfg region */
    check("cfg version", rd32(VMAPPLE_CONFIG + 0), 2);
    check("cfg nr_cpus", rd32(VMAPPLE_CONFIG + 4), 1);
    uint64_t rs = 0;
    hv_phys_read(&m, VMAPPLE_CONFIG + 0x20, &rs, 8);
    check("cfg ram_size", rs, RAM_SIZE);
    char soc[20];
    for (int i = 0; i < 19; i++) soc[i] = (char)rd8(VMAPPLE_CONFIG + 0x584 + i);
    check("cfg soc_name", memcmp(soc, "Apple M1 (Virtual)", 19), 0);
    check("cfg mac_en0", rd8(VMAPPLE_CONFIG + 0x40 + 5), 0x56);
    uint32_t r1 = rd32(VMAPPLE_CONFIG + 0x38), r2 = rd32(VMAPPLE_CONFIG + 0x38);
    check("cfg rnd changes on every read", r1 != r2, 1);
    wr32(VMAPPLE_CONFIG + 0x3ac, 0x290001);
    check("cfg scratch is writable", rd32(VMAPPLE_CONFIG + 0x3ac), 0x290001);

    /* PL031 */
    uint32_t t = rd32(VMAPPLE_RTC);
    check("RTC within 2 s of host time", (uint64_t)((int64_t)t - (int64_t)time(NULL) + 2) <= 4, 1);
    wr32(VMAPPLE_RTC + 8, 1000000);
    check("RTC load", rd32(VMAPPLE_RTC) - 1000000 <= 2, 1);
    check("RTC PeriphID0", rd32(VMAPPLE_RTC + 0xfe0), 0x31);
    wr32(VMAPPLE_RTC + 0x10, 1);
    wr32(VMAPPLE_RTC + 4, rd32(VMAPPLE_RTC)); /* match now */
    check("RTC alarm on SPI 2", board.gic->level[32 + VMAPPLE_IRQ_RTC], 1);
    wr32(VMAPPLE_RTC + 0x1c, 1);
    check("RTC alarm cleared", board.gic->level[32 + VMAPPLE_IRQ_RTC], 0);

    /* PL011 receive side */
    wr32(VMAPPLE_UART + 0x38, 1u << 4);  /* IMSC: RX */
    check("UART RX empty", (rd32(VMAPPLE_UART + 0x18) >> 4) & 1, 1);
    hv_pl011_receive(board.uart, 'Z');
    check("UART RX line", board.gic->level[32 + VMAPPLE_IRQ_UART], 1);
    check("UART DR", rd32(VMAPPLE_UART), 'Z');
    check("UART RX line drops", board.gic->level[32 + VMAPPLE_IRQ_UART], 0);
    wr32(VMAPPLE_UART + 0x38, 0);
}

static void test_bdif(HvDisk *root, HvDisk *aux) {
    /* request at RAM+0x1000: sector cmd, data, retval */
    uint64_t base = VMAPPLE_MEM;
    uint64_t req = base + 0x1000, sec = base + 0x2000, data = base + 0x3000, ret = base + 0x4000;
    uint32_t sector[4] = {0, 0, 3, 0};
    memcpy(ram(sec), sector, 16);
    uint8_t r[48] = {0};
    uint64_t a;
    uint32_t l, f;
    a = sec; l = 16; f = 0; memcpy(r, &a, 8); memcpy(r + 8, &l, 4); memcpy(r + 12, &f, 4);
    a = data; l = 1024; f = 0x00030001; memcpy(r + 16, &a, 8); memcpy(r + 24, &l, 4); memcpy(r + 28, &f, 4);
    a = ret; l = 1; f = 0; memcpy(r + 32, &a, 8); memcpy(r + 40, &l, 4); memcpy(r + 44, &f, 4);
    memcpy(ram(req), r, 48);
    check("bdif status", rd32(VMAPPLE_BDOOR), 1);
    check("bdif root capacity", rd32(VMAPPLE_BDOOR + 0x420), root->size / 512);
    check("bdif aux capacity", rd32(VMAPPLE_BDOOR + 0x10000 + 0x420), aux->size / 512);
    uint64_t original_size = root->size;
    root->size = 96ull << 30;
    check("bdif expanded root capacity", rd32(VMAPPLE_BDOOR + 0x420), (96ull << 30) / 512);
    root->size = original_size;
    for (int which = 0; which < 2; which++) {
        HvDisk *d = which ? aux : root;
        ram(ret)[0] = 0xee;
        wr64(VMAPPLE_BDOOR + (which ? 0x10000 : 0) + 0x408, req);
        static uint8_t want[1024];
        hv_disk_read(d, 3 * 512, want, 1024);
        check(which ? "bdif aux read ok" : "bdif root read ok", ram(ret)[0], 0);
        check(which ? "bdif aux data" : "bdif root data", memcmp(ram(data), want, 1024), 0);
    }

    /* The 27.3 upgrade firmware reads this asset in one request. */
    const uint32_t large_length = 285216768;
    const uint64_t disk_offset = 4ull << 20;
    const uint64_t large_data = base + (32ull << 20);
    const uint8_t marker = 0xa7;
    check("large boot disk fixture", ftruncate(root->fd, (off_t)(disk_offset + large_length)), 0);
    root->size = disk_offset + large_length;
    check("large boot asset first marker", pwrite(root->fd, &marker, 1, (off_t)disk_offset), 1);
    check("large boot asset last marker", pwrite(root->fd, &marker, 1, (off_t)(root->size - 1)), 1);
    sector[2] = (uint32_t)(disk_offset / 512);
    memcpy(ram(sec), sector, sizeof sector);
    memcpy(r + 16, &large_data, sizeof large_data);
    memcpy(r + 24, &large_length, sizeof large_length);
    memcpy(ram(req), r, sizeof r);
    ram(ret)[0] = 0xee;
    wr64(VMAPPLE_BDOOR + 0x408, req);
    check("bdif large boot asset read", ram(ret)[0], 0);
    check("bdif large read first byte", ram(large_data)[0], marker);
    check("bdif large read last byte", ram(large_data)[large_length - 1], marker);

    uint64_t invalid_buffer = base + RAM_SIZE - 1024;
    memcpy(r + 16, &invalid_buffer, sizeof invalid_buffer);
    memcpy(ram(req), r, sizeof r);
    wr64(VMAPPLE_BDOOR + 0x408, req);
    check("bdif rejects large read outside guest RAM", ram(ret)[0], 1);
    check("restore boot disk fixture", ftruncate(root->fd, (off_t)original_size), 0);
    root->size = original_size;
}

/* A small virtio driver, as a guest would do it. */
static uint64_t find_slot(uint16_t vendor, uint16_t device, int nth) {
    for (int s = 0; s < 32; s++) {
        uint32_t id = rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)s << 15));
        if (id == ((uint32_t)device << 16 | vendor) && nth-- == 0) return (uint64_t)s;
    }
    return ~0ull;
}

static void setup_queue(uint64_t bar, uint64_t qr, unsigned q) {
    memset(ram(qr), 0, 0x4000);
    wr16(bar + 0x16, (uint16_t)q);
    wr16(bar + 0x18, 16);
    wr64(bar + 0x20, qr);
    wr64(bar + 0x28, qr + 0x1000);
    wr64(bar + 0x30, qr + 0x2000);
    wr16(bar + 0x1c, 1);
}

static uint64_t setup_virtio_features(int slot, uint64_t bar, uint64_t ring, uint32_t low) {
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    wr32(cfg + 0x20, 0xffffffff);
    check("BAR4 size 16 KB, 64-bit", rd32(cfg + 0x20), 0xffffc004);
    wr32(cfg + 0x20, (uint32_t)bar);
    wr32(cfg + 0x24, 0);
    wr16(cfg + 0x04, 0x6); /* memory, bus master */
    /* walk the capabilities to the common config */
    uint8_t cap = rd8(cfg + 0x34);
    int found = 0;
    while (cap) {
        if (rd8(cfg + cap) == 0x09 && rd8(cfg + cap + 3) == 1 && rd8(cfg + cap + 4) == 4) found = 1;
        cap = rd8(cfg + cap + 1);
    }
    check("virtio common cfg capability", found, 1);
    wr8(bar + 0x14, 0);
    wr8(bar + 0x14, 1 | 2); /* ACKNOWLEDGE, DRIVER */
    wr32(bar + 0x00, 1);
    check("VERSION_1 offered", rd32(bar + 0x04) & 1, 1);
    wr32(bar + 0x08, 0);
    wr32(bar + 0x0c, low);
    wr32(bar + 0x08, 1);
    wr32(bar + 0x0c, 1);
    wr8(bar + 0x14, 1 | 2 | 8);
    check("FEATURES_OK", rd8(bar + 0x14) & 8, 8);
    for (int q = 0; q < 2; q++) setup_queue(bar, ring + (uint64_t)q * 0x4000, q);
    wr8(bar + 0x14, 1 | 2 | 8 | 4);
    return ring;
}

static uint64_t setup_virtio(int slot, uint64_t bar, uint64_t ring) {
    return setup_virtio_features(slot, bar, ring, 0);
}

static void put_desc(uint64_t table, int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint8_t *d = ram(table + 16u * i);
    memcpy(d, &addr, 8);
    memcpy(d + 8, &len, 4);
    memcpy(d + 12, &flags, 2);
    memcpy(d + 14, &next, 2);
}

static void offer(uint64_t ring, uint16_t head) {
    uint16_t *avail = (uint16_t *)ram(ring + 0x1000);
    avail[2 + avail[1] % 16] = head;
    avail[1]++;
}

static uint16_t used_idx(uint64_t ring) {
    return ((uint16_t *)ram(ring + 0x2000))[1];
}

static void test_sound_wakes(void) {
    HvVirtioSnd *d = board.snd;
    if (!d) return;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x500000, ring = VMAPPLE_MEM + 0x1400000;
    setup_virtio(d->vio.pci.slot, bar, ring);
    ring += 0x8000;
    setup_queue(bar, ring, 2); /* transmit queue */
    uint64_t data = ring + 0x4000, status = data + HV_VSND_RING + 0x4000;
    uint32_t first = HV_VSND_RING - 4096;
    put_desc(ring, 0, data, first + 4, 1, 1);
    put_desc(ring, 1, status, 8, 2, 0);
    put_desc(ring, 2, data + HV_VSND_RING, 8192 + 4, 1, 3);
    put_desc(ring, 3, status + 8, 8, 2, 0);
    offer(ring, 0);
    offer(ring, 2);
    wr16(bar + 0x3008, 2);
    check("only first sound buffer fits", d->xfers, 1);

    int interval = m.stats_interval;
    m.stats_interval = 1;
    uint64_t wakes = m.stats.kick_src[3];
    static uint8_t out[HV_VSND_RING];
    check("partial audio pull", hv_virtio_snd_pull(d, out, 2048), 2048);
    check("early pull lets CPU sleep", m.stats.kick_src[3], wakes);
    hv_virtio_snd_pull(d, out, 2048);
    check("enough room for waiting audio wakes CPU", m.stats.kick_src[3], wakes + 1);
    hv_virtio_snd_poll(d);
    check("second sound buffer copied", d->xfers, 2);
    check("refill returns no buffer early", used_idx(ring), 0);
    hv_virtio_snd_pull(d, out, first - 4097);
    check("one byte before completion lets CPU sleep", m.stats.kick_src[3], wakes + 1);
    hv_virtio_snd_pull(d, out, 1);
    hv_virtio_snd_poll(d);
    check("completed first sound buffer", used_idx(ring), 1);
    check("completion woke CPU", m.stats.kick_src[3], wakes + 2);
    hv_virtio_snd_pull(d, out, 8192);
    hv_virtio_snd_poll(d);
    check("completed second sound buffer", used_idx(ring), 2);
    check("empty pull", hv_virtio_snd_pull(d, out, 8), 0);
    check("empty pull lets CPU sleep", m.stats.kick_src[3], wakes + 3);
    put_desc(ring, 4, data, 4, 1, 5); /* stream header with no PCM */
    put_desc(ring, 5, status + 16, 8, 2, 0);
    offer(ring, 4);
    wr16(bar + 0x3008, 2);
    check("empty sound buffer needs no further render", m.stats.kick_src[3], wakes + 4);
    hv_virtio_snd_poll(d);
    check("empty sound buffer returned", used_idx(ring), 3);
    m.stats_interval = interval;
}

/* virtio-fs: FUSE requests on the request queue, as Apple's driver sends them, against a folder in the work dir. */
static uint64_t fs_bar, fs_ring, fs_unique;
static uint16_t fs_used;

/* One request: header and arguments in one readable buffer, the reply in one writable one. The reply's error. */
static int32_t fs_call(uint32_t op, uint64_t node, const void *arg, uint32_t arglen, void *out, uint32_t cap, uint32_t *got) {
    uint64_t req = fs_ring + 0x8000, rep = fs_ring + 0x20000;
    uint32_t in[10] = {40 + arglen, op};
    uint64_t unique = ++fs_unique;
    memcpy(in + 2, &unique, 8);
    memcpy(in + 4, &node, 8);
    memcpy(ram(req), in, 40);
    memcpy(ram(req + 40), arg, arglen);
    memset(ram(rep), 0xee, 16);
    put_desc(fs_ring, 0, req, 40 + arglen, 1, 1);
    put_desc(fs_ring, 1, rep, 16 + cap, 2, 0);
    offer(fs_ring, 0);
    wr16(fs_bar + 0x3004, 1); /* the request queue */
    fs_used++;
    for (int i = 0; i < 2000 && used_idx(fs_ring) != fs_used; i++) {
        hv_virtio_fs_poll(board.fs);
        usleep(1000);
    }
    if (used_idx(fs_ring) != fs_used) return 1000; /* no answer */
    uint32_t len;
    int32_t err;
    uint64_t u;
    memcpy(&len, ram(rep), 4), memcpy(&err, ram(rep + 4), 4), memcpy(&u, ram(rep + 8), 8);
    if (u != unique || len < 16) return 1001;
    if (out) memcpy(out, ram(rep + 16), len - 16 < cap ? len - 16 : cap);
    if (got) *got = len - 16;
    return err;
}

static uint64_t fs_lookup(uint64_t parent, const char *name, int32_t *err, uint32_t *mode) {
    uint8_t e[128] = {0};
    *err = fs_call(1, parent, name, (uint32_t)strlen(name) + 1, e, sizeof e, NULL);
    uint64_t id;
    memcpy(&id, e, 8);
    if (mode) memcpy(mode, e + 40 + 60, 4); /* entry_out: 40 bytes, then fuse_attr with mode at 60 */
    return *err ? 0 : id;
}

static uint64_t fs_open(uint64_t node, uint32_t flags, int32_t *err) {
    uint32_t in[2] = {flags, 0};
    uint8_t o[16] = {0};
    *err = fs_call(14, node, in, 8, o, 16, NULL);
    uint64_t fh;
    memcpy(&fh, o, 8);
    return fh;
}

/* Whether a folder node's listing has name. */
/* READDIR from the start through an open folder handle: whether name is listed. */
static int fs_lists_fh(uint64_t node, uint64_t fh, const char *name) {
    uint64_t rd[5] = {fh, 0, 8192};
    static uint8_t buf[8192];
    uint32_t n = 0;
    int found = 0;
    if (fs_call(28, node, rd, 40, buf, sizeof buf, &n) == 0)
        for (uint32_t at = 0; at + 24 <= n;) {
            uint32_t len;
            memcpy(&len, buf + at + 16, 4);
            if (len == strlen(name) && !memcmp(buf + at + 24, name, len)) found = 1;
            at += (24 + len + 7) & ~7u;
        }
    return found;
}

static uint64_t fs_opendir(uint64_t node) {
    uint64_t fh = 0;
    uint32_t in[2] = {0, 0}; /* OPENDIR: flags as OPEN's */
    uint8_t o[16] = {0};
    if (fs_call(27, node, in, 8, o, 16, NULL)) return UINT64_MAX;
    memcpy(&fh, o, 8);
    return fh;
}

static void fs_releasedir(uint64_t node, uint64_t fh) {
    uint64_t rel[3] = {fh};
    fs_call(29, node, rel, 24, NULL, 0, NULL);
}

static int fs_lists(uint64_t node, const char *name) {
    uint64_t fh = fs_opendir(node);
    if (fh == UINT64_MAX) return -1;
    int found = fs_lists_fh(node, fh, name);
    fs_releasedir(node, fh);
    return found;
}

static void test_virtio_fs(const char *dir) {
    HvVirtioFs *f = board.fs;
    check("virtio-fs present with a shared folder", f != NULL, 1);
    if (!f) return;
    int slot = (int)find_slot(0x1af4, 0x105a, 0);
    check("virtio-fs enumerated (type 26)", slot == (int)f->vio.pci.slot, 1);
    fs_bar = VMAPPLE_PCIE_MMIO + 0x600000;
    fs_ring = setup_virtio(slot, fs_bar, VMAPPLE_MEM + 0x3000000) + 0x4000; /* queue 1 */
    char tag[37] = {0};
    for (int i = 0; i < 36; i++) tag[i] = (char)rd8(fs_bar + 0x2000 + i);
    check("tag in the device config", strcmp(tag, HV_VFS_TAG), 0);
    check("one request queue", rd32(fs_bar + 0x2000 + 36), 1);

    uint32_t init[16] = {7, 36, 16384, 0x60000000};
    uint32_t io[16] = {0}, n = 0;
    check("INIT", (uint32_t)fs_call(26, 0, init, sizeof init, io, sizeof io, &n), 0);
    check("INIT reply size", n, 64);
    check("INIT version", io[0] << 8 | io[1], 7u << 8 | 36);
    check("INIT max_write", io[5], 1u << 20);

    int32_t err;
    uint32_t mode = 0;
    uint64_t hello = fs_lookup(1, "hello.txt", &err, &mode);
    check("LOOKUP a file", err == 0 && hello > 1, 1);
    check("LOOKUP mode", mode & S_IFMT, S_IFREG);
    uint64_t fh = fs_open(hello, 0, &err);
    check("OPEN", err == 0 && fh, 1);
    char source[1024];
    struct stat identity = {0};
    snprintf(source, sizeof source, "%s/hello.txt", dir);
    check("export waits for open file", stat(source, &identity) == 0 &&
          hv_virtio_fs_file_open(f, identity.st_dev, identity.st_ino) == 1, 1);
    check("same inode on a different volume", hv_virtio_fs_file_open(f, identity.st_dev + 1, identity.st_ino), 0);
    uint64_t stamp[2] = {0};
    check("shared creation date", m.shared_birthtime &&
          m.shared_birthtime(m.shared_files, hello, identity.st_ino, stamp) &&
          stamp[0] == (uint64_t)identity.st_birthtimespec.tv_sec &&
          stamp[1] == (uint64_t)identity.st_birthtimespec.tv_nsec, 1);
    check("mismatched inode has no creation date", m.shared_birthtime(m.shared_files, hello, identity.st_ino + 1, stamp), 0);
    uint64_t rd[5] = {fh, 0, 4096};
    char text[64] = {0};
    check("READ", (uint32_t)fs_call(15, hello, rd, 40, text, sizeof text, &n), 0);
    check("READ data", n == 10 && !memcmp(text, "hello, mac", 10), 1);
    uint64_t rel[3] = {fh};
    check("RELEASE", (uint32_t)fs_call(18, hello, rel, 24, NULL, 0, NULL), 0);
    check("export recognizes closed file", hv_virtio_fs_file_open(f, identity.st_dev, identity.st_ino), 0);
    check("READ after RELEASE refused", (uint32_t)fs_call(15, hello, rd, 40, text, sizeof text, NULL), (uint32_t)-9);

    /* Nothing leads out of the folder: names are single components, ".." stops at the top, links aren't followed. */
    uint64_t up = fs_lookup(1, "..", &err, NULL);
    check("'..' of the folder is the folder", err == 0 && up == 1, 1);
    fs_lookup(1, "../hello.txt", &err, NULL);
    check("a path as a name refused", (uint32_t)err, (uint32_t)-22);
    uint64_t out = fs_lookup(1, "out", &err, &mode);
    check("a link looked up as a link", err == 0 && (mode & S_IFMT) == S_IFLNK, 1);
    fs_lookup(out, "hosts", &err, NULL);
    check("not through a link to a folder", err < 0, 1);
    fs_open(out, 0, &err);
    check("a link not opened", err < 0, 1);
    uint64_t sub = fs_lookup(1, "sub", &err, NULL);
    uint8_t ln[8 + 16];
    memcpy(ln, &out, 8);
    memcpy(ln + 8, "lnk", 4);
    fs_call(13, sub, ln, 12, NULL, 0, NULL); /* a hard link to the link: whatever it does, it stays a link */
    struct stat st;
    char path[1024];
    snprintf(path, sizeof path, "%s/sub/lnk", dir);
    check("a hard link of a link is a link", lstat(path, &st) != 0 || S_ISLNK(st.st_mode), 1);

    /* CREATE, WRITE, then RENAME into the subfolder. */
    uint8_t cr[16 + 16] = {0};
    uint32_t cflags = 01 | 0100, cmode = 0644;
    memcpy(cr, &cflags, 4), memcpy(cr + 4, &cmode, 4);
    memcpy(cr + 16, "new.txt", 8);
    uint8_t co[144] = {0};
    check("CREATE", (uint32_t)fs_call(35, 1, cr, 24, co, sizeof co, &n), 0);
    check("CREATE reply size", n, 144);
    uint64_t nid, nfh;
    memcpy(&nid, co, 8), memcpy(&nfh, co + 128, 8);
    uint8_t wr[40 + 3] = {0};
    memcpy(wr, &nfh, 8);
    uint32_t wsize = 3;
    memcpy(wr + 16, &wsize, 4);
    memcpy(wr + 40, "abc", 3);
    uint32_t wo[2] = {0};
    check("WRITE", (uint32_t)fs_call(16, nid, wr, sizeof wr, wo, 8, NULL), 0);
    check("WRITE size", wo[0], 3);
    rel[0] = nfh;
    fs_call(18, nid, rel, 24, NULL, 0, NULL);
    uint8_t rn[8 + 8 + 10] = {0};
    memcpy(rn, &sub, 8);
    memcpy(rn + 8, "new.txt", 8);
    memcpy(rn + 16, "moved.txt", 10);
    check("RENAME", (uint32_t)fs_call(12, 1, rn, sizeof rn, NULL, 0, NULL), 0);
    snprintf(path, sizeof path, "%s/sub/moved.txt", dir);
    char back[8] = {0};
    int fd = open(path, O_RDONLY);
    check("the write reached the folder", fd >= 0 && read(fd, back, sizeof back) == 3 && !memcmp(back, "abc", 3), 1);
    if (fd >= 0) close(fd);

    uint8_t sf[80] = {0};
    check("STATFS", (uint32_t)fs_call(17, 1, NULL, 0, sf, sizeof sf, NULL), 0);
    uint32_t bsize;
    memcpy(&bsize, sf + 40, 4);
    check("STATFS I/O size", bsize, 1u << 20);

    /* Saved and put back: the nodes the guest holds stay valid. */
    size_t len = hv_virtio_fs_state(f, NULL, 0);
    uint8_t *saved = malloc(len);
    check("state saved", hv_virtio_fs_state(f, saved, len), len);
    check("state put back", (uint32_t)hv_virtio_fs_set_state(f, saved, len), 0);
    free(saved);
    fh = fs_open(hello, 0, &err);
    check("a node from before still opens", err == 0 && fh, 1);
    rd[0] = fh;
    memset(text, 0, sizeof text);
    check("and reads", (uint32_t)fs_call(15, hello, rd, 40, text, sizeof text, &n) == 0 && n == 10, 1);

    /* A folder added from elsewhere: at the top of the share, by name, in place of a real entry of that name. */
    /* macOS keeps a folder's handle open and lists through it again: each listing shows what changed since. */
    uint64_t dh = fs_opendir(1);
    check("not there yet", fs_lists_fh(1, dh, "late.txt"), 0);
    snprintf(path, sizeof path, "%s/late.txt", dir);
    close(open(path, O_CREAT | O_WRONLY, 0644));
    check("a file made on the iPad shows in the next listing", fs_lists_fh(1, dh, "late.txt"), 1);
    unlink(path);
    check("and is gone from the one after", fs_lists_fh(1, dh, "late.txt"), 0);
    fs_releasedir(1, dh);

    char card[1100];
    snprintf(card, sizeof card, "%s-card", dir);
    mkdir(card, 0755);
    snprintf(path, sizeof path, "%s/card.txt", card);
    int cf = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    check("card fixture", cf >= 0 && write(cf, "on the card", 11) == 11, 1);
    if (cf >= 0) close(cf);
    snprintf(path, sizeof path, "%s/Card", dir);
    mkdir(path, 0755); /* a real folder by the same name, hidden while the card is shared */
    check("add a folder", (uint32_t)hv_virtio_fs_add_folder("Card", card), 0);
    check("a name with a slash refused", (uint32_t)hv_virtio_fs_add_folder("a/b", card), (uint32_t)-EINVAL);
    check("listed at the top", fs_lists(1, "Card"), 1);
    uint64_t top = fs_lookup(1, "Card", &err, &mode);
    check("looked up as a folder", err == 0 && top > 1 && (mode & S_IFMT) == S_IFDIR, 1);
    check("the same node again", fs_lookup(1, "Card", &err, NULL), top);
    check("its listing is the card's", fs_lists(top, "card.txt"), 1);
    uint64_t cardfile = fs_lookup(top, "card.txt", &err, NULL);
    struct stat picture = {0};
    char photo[1200];
    snprintf(photo, sizeof photo, "%s/card.txt", card);
    check("added folder creation date", !stat(photo, &picture) &&
          m.shared_birthtime(m.shared_files, cardfile, picture.st_ino, stamp) &&
          stamp[0] == (uint64_t)picture.st_birthtimespec.tv_sec &&
          stamp[1] == (uint64_t)picture.st_birthtimespec.tv_nsec, 1);
    fh = fs_open(cardfile, 0, &err);
    rd[0] = fh;
    memset(text, 0, sizeof text);
    check("read from the added folder", fs_call(15, cardfile, rd, 40, text, sizeof text, &n) == 0 && n == 11 && !memcmp(text, "on the card", 11), 1);
    rel[0] = fh;
    fs_call(18, cardfile, rel, 24, NULL, 0, NULL);
    memcpy(cr + 16, "made.txt", 9);
    check("CREATE in the added folder", (uint32_t)fs_call(35, top, cr, 25, co, sizeof co, NULL), 0);
    memcpy(&nfh, co + 128, 8);
    rel[0] = nfh;
    fs_call(18, top, rel, 24, NULL, 0, NULL);
    snprintf(path, sizeof path, "%s/made.txt", card);
    check("made on the card", access(path, F_OK), 0);
    uint64_t cards_up = fs_lookup(top, "..", &err, NULL);
    check("'..' of the added folder is the top", cards_up, 1);
    check("the Mac can't remove it", (uint32_t)fs_call(11, 1, "Card", 5, NULL, 0, NULL), (uint32_t)-1);
    uint8_t md[8 + 5] = {0};
    memcpy(md + 8, "Card", 5);
    check("or make one by its name", (uint32_t)fs_call(9, 1, md, sizeof md, co, 128, NULL), (uint32_t)-17);
    memcpy(rn, &sub, 8);
    memcpy(rn + 8, "Card\0x\0", 7);
    check("or rename it", (uint32_t)fs_call(12, 1, rn, 15, NULL, 0, NULL), (uint32_t)-1);
    uint8_t sfc[80] = {0};
    check("STATFS of the added folder", (uint32_t)fs_call(17, top, NULL, 0, sfc, sizeof sfc, NULL), 0);

    /* Saved and put back with the folder still added: its node finds it again by name. */
    len = hv_virtio_fs_state(f, NULL, 0);
    saved = malloc(len);
    hv_virtio_fs_state(f, saved, len);
    check("put back with an added folder", (uint32_t)hv_virtio_fs_set_state(f, saved, len), 0);
    free(saved);
    check("its node still reads the card", fs_lists(top, "card.txt"), 1);
    check("no stale date after restoring", m.shared_birthtime(m.shared_files, cardfile, picture.st_ino, stamp), 0);
    uint64_t attr[13] = {0};
    check("GETATTR refreshes the creation date", !fs_call(3, cardfile, NULL, 0, attr, sizeof attr, &n) &&
          n == sizeof attr && attr[2] == picture.st_ino && attr[7] == (uint64_t)picture.st_ctimespec.tv_sec &&
          m.shared_birthtime(m.shared_files, cardfile, picture.st_ino, stamp) &&
          stamp[0] == (uint64_t)picture.st_birthtimespec.tv_sec, 1);
    uint32_t setdate[22] = {HV_FATTR_BIRTHTIME, 1620277689, [21] = 123456789};
    check("set creation date on added folder's file", !fs_call(4, cardfile, setdate, sizeof setdate, attr, sizeof attr, &n) &&
          m.shared_birthtime(m.shared_files, cardfile, picture.st_ino, stamp) &&
          stamp[0] == setdate[1] && stamp[1] == setdate[21], 1);
    setdate[1]++, setdate[21] = 1000000000;
    check("invalid creation date rejected", fs_call(4, cardfile, setdate, sizeof setdate, attr, sizeof attr, &n) == -22, 1);
    check("host kept creation and modification dates", !stat(photo, &identity) &&
          identity.st_birthtimespec.tv_sec == 1620277689 && identity.st_birthtimespec.tv_nsec == 123456789 &&
          identity.st_mtimespec.tv_sec == picture.st_mtimespec.tv_sec &&
          identity.st_mtimespec.tv_nsec == picture.st_mtimespec.tv_nsec, 1);

    /* Shared again (the iPad does so each time Details opens): the same folder changes nothing; another folder at the
       same path (a drive connected anew) replaces it, and the old node is stale. */
    check("the same folder again", (uint32_t)hv_virtio_fs_add_folder("Card", card), 0);
    check("its node is kept", fs_lists(top, "card.txt"), 1);
    char moved[1200];
    snprintf(moved, sizeof moved, "%s-old", card);
    rename(card, moved);
    mkdir(card, 0755);
    check("a new folder at the same path", (uint32_t)hv_virtio_fs_add_folder("Card", card), 0);
    check("the old node is gone", fs_lookup(top, "card.txt", &err, NULL) == 0 && err == -2, 1);
    uint64_t fresh = fs_lookup(1, "Card", &err, NULL);
    check("the name finds the new folder", err == 0 && fresh != top && fs_lists(fresh, "card.txt") == 0, 1);
    rmdir(card);
    rename(moved, card);
    check("and back", (uint32_t)hv_virtio_fs_add_folder("Card", card), 0);
    check("the name finds the card again", fs_lists(fs_lookup(1, "Card", &err, NULL), "card.txt"), 1);

    /* Taken away while the Mac runs: gone from the top, the real folder is back, the old node is stale. */
    hv_virtio_fs_remove_folder("Card");
    check("no longer listed", fs_lists(1, "card.txt") == 0 && fs_lookup(top, "card.txt", &err, NULL) == 0 && err == -2, 1);
    uint64_t real = fs_lookup(1, "Card", &err, NULL);
    check("the real folder by that name is back", err == 0 && real != top && fs_lists(real, "card.txt") == 0, 1);
    unlink(path);
    snprintf(path, sizeof path, "%s/card.txt", card);
    unlink(path);
    rmdir(card);
    snprintf(path, sizeof path, "%s/Card", dir);
    rmdir(path);
}

static void test_virtio_blk(HvDisk *aux) {
    int slot = (int)find_slot(0x106b, 0x1a00, 0);
    check("Apple virtio-blk (aux) enumerated", slot != (int)~0u, 1);
    if (slot < 0 || slot >= 32) return;
    check("class: SCSI storage", rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15) + 8) >> 8, 0x010000);
    /* Walk the capabilities as AppleVirtIO's transport does: vendor data, cfg_type 9, vendor 0x106b. */
    {
        uint64_t c = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
        int found = 0;
        for (uint8_t at = rd8(c + 0x34); at; at = rd8(c + at + 1)) {
            if (rd8(c + at) != 0x09 || rd8(c + at + 3) != 9) continue;
            uint16_t vend = (uint16_t)(rd8(c + at + 4) | rd8(c + at + 5) << 8);
            if (vend == 0x106b && rd8(c + at + 2) >= 6 + 8 && (rd8(c + at + 6) & 1)) found = 1;
        }
        check("Apple vendor data says: not inline-encrypted", found, 1);
    }
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x100000;
    uint64_t ring = setup_virtio_features(slot, bar, VMAPPLE_MEM + 0x100000, 1u << 13); /* the driver takes DISCARD */
    wr32(bar + 0x00, 0);
    check("blk offers DISCARD", rd32(bar + 0x04) >> 13 & 1, 1);
    check("blk max_discard_sectors", rd32(bar + 0x2000 + 36), 1u << 22);
    check("blk max_discard_seg", rd32(bar + 0x2000 + 40), 64);
    check("blk capacity", rd32(bar + 0x2000), (uint32_t)(aux->size / 512));
    check("apple type in max_secure_erase_sectors", rd32(bar + 0x2000 + 60), HV_VBLK_AUX);

    uint64_t hdr = VMAPPLE_MEM + 0x200000, data = hdr + 0x1000, status = hdr + 0x3000;
    /* read sectors 5-6 */
    uint32_t h[4] = {0, 0, 5, 0};
    memcpy(ram(hdr), h, 16);
    put_desc(ring, 0, hdr, 16, 1, 1);
    put_desc(ring, 1, data, 1024, 1 | 2, 2);
    put_desc(ring, 2, status, 1, 2, 0);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    static uint8_t want[1024];
    hv_disk_read(aux, 5 * 512, want, 1024);
    check("blk read completed", used_idx(ring), 1);
    check("blk read status", ram(status)[0], 0);
    check("blk read data", memcmp(ram(data), want, 1024), 0);
    int line = 32 + VMAPPLE_IRQ_PCIE + slot;
    check("INTx raised", board.gic->level[line], 1);
    check("ISR", rd8(bar + 0x1000), 1);
    check("ISR read drops INTx", board.gic->level[line], 0);

    /* write sector 9, then read it back from the file */
    h[0] = 1;
    h[2] = 9;
    memcpy(ram(hdr), h, 16);
    for (int i = 0; i < 512; i++) ram(data)[i] = (uint8_t)(i ^ 0x5a);
    put_desc(ring, 3, hdr, 16, 1, 4);
    put_desc(ring, 4, data, 512, 1, 5);
    put_desc(ring, 5, status, 1, 2, 0);
    offer(ring, 3);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    uint8_t back[512];
    hv_disk_read(aux, 9 * 512, back, 512);
    check("blk write status", ram(status)[0], 0);
    check("blk write reached the file", memcmp(back, ram(data), 512), 0);

    /* Apple barrier, then an unknown type */
    h[0] = 0x10000;
    memcpy(ram(hdr), h, 16);
    put_desc(ring, 6, hdr, 16, 1, 7);
    put_desc(ring, 7, status, 1, 2, 0);
    offer(ring, 6);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    check("Apple barrier OK", ram(status)[0], 0);
    h[0] = 77;
    memcpy(ram(hdr), h, 16);
    offer(ring, 6);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    check("unknown request UNSUPP", ram(status)[0], 2);
    check("four requests used", used_idx(ring), 4);

    /* The last buffer can hold both payload and status. Leave gaps so a read
       into the wrong guest page or beyond the status byte is visible. */
    h[0] = 0;
    h[2] = 5;
    memcpy(ram(hdr), h, sizeof h);
    const uint64_t pages[] = {data + 0x8000, data + 0x10000, data + 0x6000};
    const uint32_t parts[] = {301, 366, 357};
    put_desc(ring, 0, hdr, 16, 1, 1);
    for (int i = 0; i < 3; i++) {
        memset(ram(pages[i] - 1), 0xaa, parts[i] + 3);
        put_desc(ring, i + 1, pages[i], parts[i] + (i == 2), i == 2 ? 2 : 3, i + 2);
    }
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("scattered read completed", used_idx(ring), 5);
    check("scattered read used length", rd32(ring + 0x2000 + 8 + 4 * 8), 1025);
    for (int i = 0, pos = 0; i < 3; i++) {
        check("scattered read data", memcmp(ram(pages[i]), want + pos, parts[i]), 0);
        check("scattered read leading guard", ram(pages[i] - 1)[0], 0xaa);
        check("scattered read trailing guard", ram(pages[i])[parts[i] + (i == 2)], 0xaa);
        pos += parts[i];
    }
    check("scattered read inline status", ram(pages[2])[parts[2]], 0);

    h[0] = 1;
    h[2] = 12;
    memcpy(ram(hdr), h, sizeof h);
    for (int i = 0; i < 3; i++)
        put_desc(ring, i + 1, pages[i], parts[i], 1, i + 2);
    put_desc(ring, 4, status, 1, 2, 0);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("scattered write status", ram(status)[0], 0);
    check("scattered write used length", rd32(ring + 0x2000 + 8 + 5 * 8), 1);
    uint8_t actual[1024];
    check("read scattered write back", hv_disk_read(aux, 12 * 512, actual, sizeof actual), 0);
    check("scattered write data", memcmp(actual, want, sizeof actual), 0);

    /* Discard: sectors 40-119 lie on whole 4 KB blocks of the file (the 16 KB header shifts them by 32 sectors), so they
       are deallocated and read as zeros; 130-132 do not fill a block and keep their data, as do the neighbours. */
    static uint8_t pattern[128 * 512], got[128 * 512];
    for (size_t i = 0; i < sizeof pattern; i++) pattern[i] = (uint8_t)(i * 13 + 1);
    hv_disk_write(aux, 32 * 512, pattern, sizeof pattern);
    hv_disk_flush(aux);
    struct stat before, after;
    fstat(aux->fd, &before);
    uint64_t extents = data + 0x20000;
    typedef struct { uint64_t sector; uint32_t sectors, flags; } Extent;
    Extent x[2] = {{40, 80, 0}, {130, 3, 0}};
    memcpy(ram(extents), x, sizeof x);
    h[0] = 11, h[2] = 0;
    memcpy(ram(hdr), h, sizeof h);
    put_desc(ring, 0, hdr, 16, 1, 1);
    put_desc(ring, 1, extents, sizeof x, 1, 2);
    put_desc(ring, 2, status, 1, 2, 0);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("discard status", ram(status)[0], 0);
    fstat(aux->fd, &after);
    check("discard gave the whole blocks back to the file system", (uint64_t)(before.st_blocks - after.st_blocks), 80);
    check("discard counted", aux->discarded, 80 * 512);
    hv_disk_read(aux, 32 * 512, got, sizeof got);
    static const uint8_t zeros[80 * 512];
    check("discarded sectors read as zeros", memcmp(got + 8 * 512, zeros, sizeof zeros), 0);
    check("sectors before the discard kept", memcmp(got, pattern, 8 * 512), 0);
    check("sectors after the discard kept", memcmp(got + 88 * 512, pattern + 88 * 512, 40 * 512), 0);
    /* Malformed: a flag (write-zeroes' unmap), and an extent past the end. */
    x[0] = (Extent){40, 8, 1};
    memcpy(ram(extents), x, 16);
    put_desc(ring, 1, extents, 16, 1, 2);
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("discard with flags UNSUPP", ram(status)[0], 2);
    x[0] = (Extent){aux->size / 512, 8, 0};
    memcpy(ram(extents), x, 16);
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("discard past the end IOERR", ram(status)[0], 1);
    /* Ventura's restore erases the whole disk in one extent, past max_discard_sectors (2 GB): it is done in pieces. A
       sparse 5 GB disk, the extent everything but the last sector, like the restore's 134217727 of a 64 GB disk. */
    const uint64_t small = aux->size, big = 5ull << 30;
    check("big discard disk fixture", ftruncate(aux->fd, (off_t)(aux->offset + big)), 0);
    aux->size = big;
    const uint64_t marks[] = {4096, (2ull << 30) + 8192, (4ull << 30) + 4096, big - 8192, big - 512}; /* the last block is partial */
    for (int i = 0; i < 5; i++) hv_disk_write(aux, marks[i], pattern, 512);
    x[0] = (Extent){0, (uint32_t)(big / 512 - 1), 0};
    memcpy(ram(extents), x, 16);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("whole-disk discard past max_discard_sectors OK", ram(status)[0], 0);
    for (int i = 0; i < 4; i++) {
        hv_disk_read(aux, marks[i], got, 512);
        check("whole-disk discard zeroed every piece", memcmp(got, zeros, 512), 0);
    }
    hv_disk_read(aux, marks[4], got, 512);
    check("whole-disk discard kept the last sector", memcmp(got, pattern, 512), 0);
    x[0] = (Extent){1, (uint32_t)(big / 512), 0};
    memcpy(ram(extents), x, 16);
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("big discard one sector past the end IOERR", ram(status)[0], 1);
    check("restore discard disk fixture", ftruncate(aux->fd, (off_t)(aux->offset + small)), 0);
    aux->size = small;
    rd8(bar + 0x1000);
}

static void test_gpu_task_pages(void) {
    const uint64_t base = VMAPPLE_MEM + 0x1400000;
    const uint32_t page = (uint32_t)(base >> 14);
    uint32_t root_cmd[] = {0x38, 28, 1, 0, 0, 0, page + 1};
    memcpy(ram(base + 128), root_cmd, sizeof root_cmd);
    wr32(VMAPPLE_GFX + 0x1030, page);
    wr32(VMAPPLE_GFX + 0x1010, 128);
    wr32(VMAPPLE_GFX + 0x1004, 0x4000);
    wr32(VMAPPLE_GFX + 0x1008, sizeof root_cmd);

    uint32_t *root = (uint32_t *)ram(base + 0x4000), *top = (uint32_t *)ram(base + 0x8000);
    uint32_t *left = (uint32_t *)ram(base + 0xc000), *right = (uint32_t *)ram(base + 0x10000);
    root[0] = page + 2;
    root[1] = 2;
    top[0] = page + 3;
    top[1] = page + 4;
    left[4095] = (page + 5) | 0x80000000u;
    right[0] = 0;
    right[1] = page + 6;

    uint32_t saved[3], expected[] = {page + 5, 0, page + 6};
    hv_pvg_lite_task_pages(board.pvg, 0, 4095, 3, saved);
    check("GPU pages cross a leaf and preserve a hole", memcmp(saved, expected, sizeof saved), 0);
    left[4095] &= 0x7fffffffu;
    check("GPU mapping ignores flag changes", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    right[0] = page + 7;
    check("GPU mapping notices a filled hole", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 0);
    top[1] = 0;
    check("GPU mapping notices a removed leaf", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 0);
    saved[2] = 0;
    check("missing GPU leaf represents zero pages", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    uint32_t *outer = (uint32_t *)ram(base + 0x14000);
    outer[0] = (page + 2) | 0x80000000u;
    root[0] = page + 5;
    root[1] = 3;
    check("GPU mapping follows a third level", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    root[1] = UINT32_MAX;
    hv_pvg_lite_task_pages(board.pvg, 0, 4095, 3, saved);
    check("invalid GPU root clears all pages", saved[0] | saved[1] | saved[2], 0);
}

static void traced_step(HvVirtioInput *mouse, int dx, int dy) {
    HvWheelTicket t = hv_scroll_trace_wheel();
    hv_scroll_trace_dispatch(t, HV_WHEEL_DISPATCHED);
    hv_virtio_input_scroll_traced(mouse, dx, dy, t);
}

static void test_scroll_memory(void) {
    const uint64_t mb = 1 << 20, ms = 1000000, page = 16384;
    HvHostMem a = {.footprint = 5000 * mb, .compressed = 480 * mb, .decompressions = 10, .swapins = 25 * mb}, b = a;
    HvScrollHistory h = {0};
    HvScrollWait w = {.start = 30 * ms}, worst;
    hv_scroll_wait(&w, &a, &b, 600 * ms, 600 * ms, page);
    check("slow alone gives no memory advice", w.wait_ms, 0);
    b.swapins += 15 * mb;
    hv_scroll_wait(&w, &a, &b, 90 * ms, 80 * ms, page);
    hv_scroll_wait(&w, &a, &b, 900 * ms, 150 * ms, page);
    hv_scroll_wait(&w, &b, &a, 600 * ms, 600 * ms, page);
    check("ignore quick frames, idle gaps and counter resets", w.wait_ms, 0);
    hv_scroll_wait(&w, &a, &b, 300 * ms, 250 * ms, page);
    check("Henge swap read-back matches input wait", w.wait_ms == 250 && w.swap_mb == 15, 1);
    b = a;
    b.decompressions += 3072;
    hv_scroll_wait(&w, &a, &b, 210 * ms, 180 * ms, page);
    check("same capture keeps longer wait", w.wait_ms, 250);
    hv_scroll_record(&h, w);
    w = (HvScrollWait){.start = 2200 * ms};
    hv_scroll_wait(&w, &a, &b, 210 * ms, 180 * ms, page);
    check("process decompressions use host page size", w.decompressed_mb == 48 && !w.swap_mb, 1);
    hv_scroll_record(&h, w);
    check("two separate memory stalls", hv_scroll_recent(&h, 3000 * ms, &worst), 2);
    check("worst memory stall has its own counters", worst.swap_mb == 15 && !worst.decompressed_mb, 1);
    for (int i = 0; i < 11; i++) hv_scroll_record(&h, (HvScrollWait){0});
    check("memory evidence ages out with new inputs", hv_scroll_recent(&h, 30000 * ms, &worst), 1);
    check("memory evidence expires on its own", hv_scroll_recent(&h, 604000 * ms, &worst), 0);
}

static void test_wheel_trace(HvVirtioInput *mouse, uint64_t q) {
    FILE *log = tmpfile();
    if (!log) exit(1);
    int saved = dup(STDERR_FILENO);
    if (saved < 0 || dup2(fileno(log), STDERR_FILENO) < 0) exit(1);
    const char *env = getenv("HV_SCROLL_TRACE");
    char *prior = env ? strdup(env) : NULL;
    setenv("HV_SCROLL_TRACE", "1", 1);
    hv_scroll_trace_setup(&m);
    HvWheelTicket stale = hv_scroll_trace_wheel();
    hv_scroll_trace_cancel();
    hv_scroll_trace_input(); /* trackpad, outside the wheel totals */
    uint64_t capture = hv_scroll_trace_active();
    uint64_t old_swap = hv_scroll_trace_scanout();
    hv_scroll_trace_dispatch(hv_scroll_trace_wheel(), HV_WHEEL_STOPPED);
    hv_scroll_trace_dispatch(stale, HV_WHEEL_EXPIRED);
    hv_scroll_trace_dispatch(hv_scroll_trace_wheel(), HV_WHEEL_EXPIRED);
    mouse->head = mouse->tail = UINT32_MAX - 2;
    traced_step(mouse, 0, 1);
    traced_step(mouse, 0, 1); /* suppressed while guest buffers are empty */
    traced_step(mouse, 1, 1); /* only the horizontal axis is submitted */
    for (int i = 0; i < 3; i++) offer(q, i);
    hv_virtio_input_poll(mouse); /* still waiting for the first SYN */
    for (int i = 3; i < 8; i++) offer(q, i);
    hv_virtio_input_poll(mouse);
    check("both measured reports delivered after ring wrap", mouse->head, mouse->tail);
    /* A delayed commit for a swap from before delivery cannot be a new frame. */
    int slot = hv_scroll_trace_commit(capture, 0, old_swap);
    hv_scroll_trace_shown(capture, slot, hv_scroll_trace_now());
    uint64_t fresh = hv_scroll_trace_scanout();
    slot = hv_scroll_trace_commit(capture, 0, fresh);
    hv_scroll_trace_shown(capture, slot, hv_scroll_trace_now());
    traced_step(mouse, 0, 1);
    for (unsigned i = 0; i < HV_VINPUT_RING; i++) hv_virtio_input_send(mouse, HV_EV_SYN, 0, 0);
    traced_step(mouse, 1, 0);
    mouse->head = mouse->tail;
    hv_scroll_trace_finish();
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0) exit(1);
    close(saved);
    rewind(log);
    char text[4096] = {0};
    fread(text, 1, sizeof text - 1, log);
    fclose(log);
    check("wheel trace accounts for every step", strstr(text, "steps=7 submitted=3 delivered=2 expired=1 stopped=1 duplicate=1") != NULL, 1);
    check("wheel trace distinguishes skips", strstr(text, "suppressed-axes=2 full=1 evicted=1") != NULL, 1);
    check("wheel trace matches shown frames", strstr(text, "delivery-to-shown=2/") != NULL, 1);
    check("trackpad counted separately", strstr(text, "8 inputs (1 trackpad samples)") != NULL, 1);
    for (unsigned i = 0; i < 300; i++) hv_scroll_trace_dispatch(hv_scroll_trace_wheel(), HV_WHEEL_EXPIRED);
    check("wheel trace capacity is bounded", hv_scroll_trace_wheel().capture, 0);
    hv_scroll_trace_cancel();
    if (prior) setenv("HV_SCROLL_TRACE", prior, 1); else unsetenv("HV_SCROLL_TRACE");
    free(prior);
    hv_scroll_trace_setup(&m);
}

static void test_mouse_report(void) {
    HvVirtioInput *mouse = board.mouse;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x400000;
    uint64_t q = setup_virtio(mouse->vio.pci.slot, bar, VMAPPLE_MEM + 0x1200000);
    uint64_t data = q + 0x8000;
    const HvInputEvent events[] = {
        {HV_EV_REL, HV_REL_X, (uint32_t)-5}, {HV_EV_REL, HV_REL_Y, 7}, {HV_EV_SYN, 0, 0}
    };
    for (int i = 0; i < 3; i++) put_desc(q, i, data + 8 * i, 8, 2, 0);
    offer(q, 0);
    hv_virtio_input_send_events(mouse, events, 3);
    hv_virtio_input_poll(mouse);
    check("mouse consumes available buffer", used_idx(q), 1);
    offer(q, 1);
    offer(q, 2);
    hv_virtio_input_poll(mouse);
    check("mouse finishes report when buffers return", used_idx(q), 3);
    check("mouse reports both axes followed by sync", memcmp(ram(data), events, sizeof events), 0);

    /* Stall the guest, then post fresh buffers. Horizontal input and a click must
       still arrive in order while repeated vertical input is being discarded. */
    const HvInputEvent click[] = {{HV_EV_KEY, HV_BTN_LEFT, 1}, {HV_EV_SYN, 0, 0}};
    const HvInputEvent stalled[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_WHEEL, 1}, {HV_EV_SYN, 0, 0},
        {HV_EV_KEY, HV_BTN_LEFT, 1}, {HV_EV_SYN, 0, 0},
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_HWHEEL, (uint32_t)-1}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_scroll_step(mouse, 0, 99);
    hv_virtio_input_send_events(mouse, click, 2);
    for (int i = 0; i < 1000; i++) hv_virtio_input_scroll_step(mouse, -5, 7);
    check("wheel stall retains one tick per axis and click", mouse->tail - mouse->head, 10);
    for (int i = 0; i < 10; i++) {
        put_desc(q, i, data + 8 * i, 8, 2, 0);
        offer(q, i);
    }
    hv_virtio_input_poll(mouse);
    check("guest received bounded wheel reports", used_idx(q), 13);
    check("wheel caps signed steps and preserves click order", memcmp(ram(data), stalled, sizeof stalled), 0);

    const HvInputEvent diagonal[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_HWHEEL, 1},
        {HV_EV_REL, HV_REL_WHEEL, (uint32_t)-1}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_scroll_step(mouse, 42, -42);
    for (int i = 0; i < 5; i++) offer(q, i);
    hv_virtio_input_poll(mouse);
    check("guest can reverse after reading wheel", memcmp(ram(data), diagonal, sizeof diagonal), 0);
    check("guest consumed diagonal report", used_idx(q), 18);

    hv_virtio_input_release_buttons(mouse);
    check("restore releases a left press already delivered", mouse->tail - mouse->head, 4);
    const HvInputEvent *up = &mouse->ring[(mouse->tail - 2) % HV_VINPUT_RING];
    check("restore releases the correct button", up->type == HV_EV_KEY && up->code == HV_BTN_LEFT && !up->value, 1);
    hv_virtio_input_release_buttons(mouse);
    check("restore avoids a second release", mouse->tail - mouse->head, 4);
    mouse->head = mouse->tail;

    for (unsigned i = 0; i < HV_VINPUT_RING - 3; i++) hv_virtio_input_send(mouse, HV_EV_SYN, 0, 0);
    uint32_t before = mouse->tail;
    hv_virtio_input_scroll_step(mouse, 1, 0);
    check("no partial wheel report in a full ring", mouse->tail, before);
    check("wheel preserves existing input in a full ring", mouse->tail - mouse->head, HV_VINPUT_RING - 3);
    mouse->head = mouse->tail;
    test_scroll_memory();
    test_wheel_trace(mouse, q);
    rd8(bar + 0x1000);
}

static uint8_t sent[2048];
static uint32_t sent_len;
static void capture_tx(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    memcpy(sent, frame, len < sizeof sent ? len : sizeof sent);
    sent_len = len;
}

/* Two in-order TCP segments with known IP and TCP checksums. The second ends a push. */
static void test_tcp_receive_offload(int slot, uint64_t bar, uint64_t ring, uint64_t buf) {
    static const uint8_t first[] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x00, 0x45, 0x00, 0x00, 0x38, 0x00, 0x0a, 0x40, 0x00, 0x40, 0x06,
        0x22, 0xa6, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x04, 0x01,
        0x08, 0xae, 0x00, 0x00, 0x0b, 0xb8, 0x00, 0x00, 0x1f, 0x40, 0x50, 0x10,
        0x04, 0x00, 0x18, 0xc2, 0x00, 0x00, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70
    };
    uint8_t second[] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x00, 0x45, 0x00, 0x00, 0x34, 0x00, 0x0b, 0x40, 0x00, 0x40, 0x06,
        0x22, 0xa9, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x04, 0x01,
        0x08, 0xae, 0x00, 0x00, 0x0b, 0xc8, 0x00, 0x00, 0x1f, 0x40, 0x50, 0x18,
        0x04, 0x00, 0xef, 0x87, 0x00, 0x00, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76,
        0x77, 0x78, 0x79, 0x7a, 0x21, 0x21
    };
    const uint8_t *frames[] = {first, second};
    const uint32_t lens[] = {sizeof first, sizeof second};
    setup_virtio_features(slot, bar, ring, (1u << 1) | (1u << 7));
    check("driver negotiated receive offload", (board.net->vio.driver_features & 0x82) == 0x82, 1);

    /* One descriptor holds the virtio header and another holds the Ethernet frame. */
    put_desc(ring, 0, buf, 12, 3, 1);
    put_desc(ring, 1, buf + 0x1000, 512, 2, 0);
    offer(ring, 0);
    uint64_t prior = board.net->rx_bytes;
    uint64_t buffers = board.net->rx_buffers;
    check("two segments received", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 2);
    check("one receive buffer used", used_idx(ring), 1);
    check("one completed receive chain", board.net->rx_buffers - buffers, 1);
    check("partial checksum and TCPv4", rd16(buf), 0x0101);
    check("receive header length", rd16(buf + 2), 54);
    check("first TCP payload size", rd16(buf + 4), 16);
    check("checksum start", rd16(buf + 6), 34);
    check("checksum offset", rd16(buf + 8), 16);
    check("one buffer chain", rd16(buf + 10), 1);
    const uint8_t *f = ram(buf + 0x1000);
    check("joined IPv4 length", f[16] * 256 + f[17], 68);
    check("last packet push retained", f[47], 0x18);
    check("combined TCP checksum seed", f[50] * 256 + f[51], 0x1847);
    check("combined payload", memcmp(f + 54, "abcdefghijklmnopqrstuvwxyz!!", 28), 0);
    check("original Ethernet byte count", board.net->rx_bytes - prior, sizeof first + sizeof second);

    put_desc(ring, 2, buf, 12 + sizeof first, 2, 0);
    offer(ring, 2);
    check("small receive buffer takes one packet", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 1);
    check("small buffer gets ordinary header", rd16(buf), 0);

    second[sizeof second - 1] ^= 1;
    put_desc(ring, 3, buf, 512, 2, 0);
    offer(ring, 3);
    check("bad checksum ends a group", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 1);
    check("ordinary packet still intact", memcmp(ram(buf + 12), first, sizeof first), 0);
}

/* One's complement sum of big-endian 16-bit words, folded. */
static uint32_t ones_sum(const uint8_t *p, uint32_t n, uint32_t sum) {
    for (uint32_t i = 0; i + 1 < n; i += 2) sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1) sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

/* A TCP or UDP checksum over IPv4 that checks out. */
static int l4_valid(const uint8_t *f, uint32_t len, uint32_t proto) {
    return ones_sum(f + 34, len - 34, ones_sum(f + 26, 8, proto + len - 34)) == 0xffff;
}

static void put_ipv4(uint8_t *f, uint8_t proto, uint16_t ip_len) {
    static const uint8_t eth[14] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x56, 0x08, 0x00};
    static const uint8_t addrs[8] = {10, 0, 2, 15, 93, 184, 216, 34};
    memcpy(f, eth, 14);
    f[14] = 0x45, f[16] = (uint8_t)(ip_len >> 8), f[17] = (uint8_t)ip_len, f[20] = 0x40, f[22] = 64, f[23] = proto;
    memcpy(f + 26, addrs, 8);
}

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }

/* The guest leaves its checksums (F_CSUM) and the cutting up of a TCP send (F_HOST_TSO4) to the device. The
   send goes on whole, its IPv4 length and header checksum and its TCP checksum made right for all of it. */
static void test_tcp_send_offload(int slot, uint64_t bar, uint64_t ring, uint64_t buf) {
    setup_virtio_features(slot, bar, ring, 1u | (1u << 11));
    check("driver negotiated send offload", (board.net->vio.driver_features & 0x801) == 0x801, 1);
    uint64_t txq = ring + 0x4000, joined = board.net->tx_joined, summed = board.net->tx_checksums;
    uint8_t *h = ram(buf), *f = h + 12;
    const uint32_t len = 54 + 1800;
    memset(h, 0, 12 + len);
    h[0] = 1, h[1] = 1; /* NEEDS_CSUM, GSO_TCPV4 */
    put_le16(h + 2, 54), put_le16(h + 4, 1000), put_le16(h + 6, 34), put_le16(h + 8, 16);
    put_ipv4(f, 6, 0); /* the length of one segment or none: the device sets it */
    f[34] = 0xc3, f[35] = 0x50, f[36] = 0x01, f[37] = 0xbb, f[41] = 7, f[46] = 0x50, f[47] = 0x18, f[48] = 0x08;
    f[50] = 0x12, f[51] = 0x34; /* not the checksum */
    for (uint32_t i = 0; i < 1800; i++) f[54 + i] = (uint8_t)(i * 7 + 3);
    put_desc(txq, 0, buf, 12 + len, 0, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("whole send handed on", sent_len, len);
    check("IPv4 length of the whole send", sent[16] * 256 + sent[17], len - 14);
    check("IPv4 header checksum", ones_sum(sent + 14, 20, 0), 0xffff);
    check("TCP checksum over the whole send", l4_valid(sent, len, 6), 1);
    check("payload untouched", sent[54 + 1799], (uint8_t)(1799 * 7 + 3));
    check("counted as many segments", board.net->tx_joined - joined, 1);

    const uint32_t ulen = 42 + 11;
    memset(h, 0, 12 + ulen);
    h[0] = 1;
    put_le16(h + 6, 34), put_le16(h + 8, 6);
    put_ipv4(f, 17, (uint16_t)(ulen - 14));
    f[34] = 0xd4, f[35] = 0x31, f[37] = 53, f[39] = (uint8_t)(ulen - 34), f[40] = 0xab;
    memcpy(f + 42, "hello world", 11);
    put_desc(txq, 1, buf, 12 + ulen, 0, 0);
    offer(txq, 1);
    wr16(bar + 0x3000 + 4, 1);
    check("UDP datagram handed on", sent_len, ulen);
    check("UDP checksum finished", l4_valid(sent, ulen, 17), 1);
    check("a single datagram joins nothing", board.net->tx_joined - joined, 1);
    check("both checksums finished here", board.net->tx_checksums - summed, 2);
}

/* Every capability stays clear of the next: the message interrupts' once began in the last field of the notify one, and
   macOS then rang the wrong doorbell for every queue but the first. */
static uint8_t check_caps(int slot) {
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    uint8_t cap = rd8(cfg + 0x34), msix = 0;
    while (cap) {
        uint8_t next = rd8(cfg + cap + 1), len = rd8(cfg + cap) == 0x11 ? 12 : rd8(cfg + cap + 2);
        if (next) check("capability ends before the next", cap + len <= next, 1);
        if (rd8(cfg + cap) == 0x11) msix = cap;
        else if (rd8(cfg + cap + 3) == 2) check("notify multiplier", (check("notify capability length", len, 20), rd32(cfg + cap + 16)), 4);
        cap = next;
    }
    return msix;
}

/* macOS learns that the network went away and came back only through a config vector of its own. */
static void test_net_msix(int slot, uint64_t bar) {
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    uint8_t cap = check_caps(slot);
    check("network MSI-X capability", cap != 0, 1);
    check("network MSI-X: three vectors", (rd16(cfg + cap + 2) & 0x7ff) + 1, 3);
    check("line interrupt: link changes go unheard", hv_virtio_net_hears_link(board.net), 0);
    uint64_t table = bar + (rd32(cfg + cap + 4) & ~7u);
    const int first = VMAPPLE_MSI_BASE + 8;
    for (int i = 0; i < 3; i++) {
        wr32(table + 16u * (unsigned)i, (uint32_t)(VMAPPLE_GIC_MSI + 0x40));
        wr32(table + 16u * (unsigned)i + 4, 0);
        wr32(table + 16u * (unsigned)i + 8, (uint32_t)(first + i));
        wr32(table + 16u * (unsigned)i + 12, 0);
        board.gic->latch[first + i] = 0;
    }
    wr16(bar + 0x10, 0);
    for (int q = 0; q < 2; q++) wr16(bar + 0x16, (uint16_t)q), wr16(bar + 0x1a, (uint16_t)(q + 1));
    wr16(cfg + cap + 2, 0x8000);
#define SENT(i) (board.gic->latch[first + (i)] ? (board.gic->latch[first + (i)] = 0, 1) : 0)
    hv_virtio_interrupt_queue(&board.net->vio, 0);
    check("receive queue's vector alone", SENT(0) << 2 | SENT(1) << 1 | SENT(2), 2);
    hv_virtio_interrupt_queue(&board.net->vio, 1);
    check("transmit queue's vector alone", SENT(0) << 2 | SENT(1) << 1 | SENT(2), 1);
    uint64_t agreed = board.net->vio.driver_features;
    board.net->vio.driver_features = agreed | 1u << 16; /* VIRTIO_NET_F_STATUS */
    check("link changes heard", hv_virtio_net_hears_link(board.net), 1);
    hv_virtio_net_set_link(board.net, 0);
    check("cable out: status", rd16(bar + 0x2000 + 6), 0);
    check("cable out: the config vector alone", SENT(0) << 2 | SENT(1) << 1 | SENT(2), 4);
    hv_virtio_net_set_link(board.net, 1);
    check("cable in: status", rd16(bar + 0x2000 + 6), 1);
    check("cable in: the config vector alone", SENT(0) << 2 | SENT(1) << 1 | SENT(2), 4);
#undef SENT
    board.net->vio.driver_features = agreed;
    /* A Mac saved before the network had message interrupts: no such capability in its registers. */
    HvVirtio old = board.net->vio;
    check("saved with message interrupts", hv_virtio_loaded_msix(&old), 1);
    old.pci.config[0x71] = 0;
    check("saved without", hv_virtio_loaded_msix(&old), 0);
    check("goes on without", old.msix_n, 0);
    check("...and hears nothing", hv_virtio_net_hears_link(&(HvVirtioNet){.vio = old}), 0);
    wr16(cfg + cap + 2, 0);
}

static void test_virtio_net(void) {
    int slot = (int)find_slot(0x1af4, 0x1041, 0);
    check("virtio-net enumerated", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32) return;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x200000;
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x300000);
    check("net MAC in config", rd8(bar + 0x2000 + 5), 0x56);
    board.net->transmit = capture_tx;
    uint64_t rxq = ring, txq = ring + 0x4000, buf = VMAPPLE_MEM + 0x400000;
    /* transmit: 12-byte header + 60-byte frame */
    memset(ram(buf), 0, 12);
    for (int i = 0; i < 60; i++) ram(buf + 12)[i] = (uint8_t)i;
    put_desc(txq, 0, buf, 72, 0, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("TX frame length", sent_len, 60);
    check("TX frame bytes", sent[59], 59);
    check("TX byte count", board.net->tx_bytes, 60);
    check("TX completion interrupt", rd8(bar + 0x1000) & 1, 1);
    wr16(txq + 0x1000, 1); /* driver polls the TX used ring */
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("polled TX completion returned", used_idx(txq), 2);
    check("polled TX frame transmitted", board.net->tx_bytes, 120);
    check("polled TX skips interrupt", rd8(bar + 0x1000) & 1, 0);
    /* receive */
    uint8_t frame[64];
    for (int i = 0; i < 64; i++) frame[i] = (uint8_t)(0xa0 + i);
    check("RX with no buffer drops", hv_virtio_net_receive(board.net, frame, 64), 0);
    put_desc(rxq, 0, buf + 0x1000, 2048, 2, 0);
    offer(rxq, 0);
    wr16(bar + 0x3000, 0);
    check("RX delivered", hv_virtio_net_receive(board.net, frame, 64), 1);
    check("RX can interrupt while TX polls", rd8(bar + 0x1000) & 1, 1);
    wr16(txq + 0x1000, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("reenabled TX interrupts", rd8(bar + 0x1000) & 1, 1);
    check("RX bytes", memcmp(ram(buf + 0x1000 + 12), frame, 64), 0);
    uint32_t used_len;
    memcpy(&used_len, ram(rxq + 0x2000 + 8), 4);
    check("RX used length", used_len, 76);
    check("RX byte count", board.net->rx_bytes, 64);
    test_net_msix(slot, bar);
    test_tcp_receive_offload(slot, bar, ring, buf);
    test_tcp_send_offload(slot, bar, ring, buf);
}

/* The battery (Apple's virtual battery, PCI 106b:1a07): the driver's 12-byte buffer gets the host's state
   {type 1, f64 percent, plugged, charging, full} once per change, again after the driver resets. */
static void test_virtio_power(void) {
    int slot = (int)find_slot(0x106b, 0x1a07, 0);
    check("battery enumerated (HV_BATTERY)", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32 || !board.power) return;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x700000;
    check("subsystem is Apple's battery", rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15) + 0x2c), 0x1a07106bu);
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x3800000), buf = VMAPPLE_MEM + 0x3900000;
    check("config byte 0: a battery", rd8(bar + 0x2000), 0);
    memset(ram(buf), 0xee, 16);
    put_desc(ring, 0, buf, 12, 2, 0); /* device-writable */
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    check("state handed over at once (HV_BATTERY=37,charging)", used_idx(ring), 1);
    check("used length 12", rd32(ring + 0x2000 + 4 + 4), 12);
    double pct;
    memcpy(&pct, ram(buf + 1), 8);
    check("message type 1", ram(buf)[0], 1);
    check("percent 37", (uint64_t)(pct * 100), 3700);
    check("plugged, charging, not full", ram(buf)[9] << 16 | ram(buf)[10] << 8 | ram(buf)[11], 0x010100);
    check("bytes after the message untouched", ram(buf)[12], 0xee);
    hv_virtio_power_poll(board.power);
    check("no change: nothing more", board.power->messages, 1);
    hv_power_set(36.5, 0, 0, 0);
    hv_virtio_power_poll(board.power);
    check("a change waits for the driver's buffer", board.power->messages, 1);
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    memcpy(&pct, ram(buf + 1), 8);
    check("then goes: 36.5%, on battery", (uint64_t)(pct * 10) << 8 | ram(buf)[9] << 2 | ram(buf)[10] << 1 | ram(buf)[11], 365u << 8);
    hv_power_set(250, 1, 0, 1);
    offer(ring, 0);
    hv_virtio_power_poll(board.power);
    memcpy(&pct, ram(buf + 1), 8);
    check("percent kept within 0-100, full", (uint64_t)pct << 8 | ram(buf)[11], 100u << 8 | 1);
    wr8(bar + 0x14, 0); /* the driver resets and starts again */
    ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x3800000);
    put_desc(ring, 0, buf, 12, 2, 0);
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    check("a new driver gets the state again", board.power->messages, 4);
    put_desc(ring, 1, buf, 8, 2, 0);
    hv_power_set(50, 0, 0, 0);
    offer(ring, 1);
    wr16(bar + 0x3000, 0);
    check("a buffer too small: used with nothing", rd32(ring + 0x2000 + 4 + 8 + 4), 0);
}

/* The memory balloon: a new target reaches the driver (config change interrupt), inflated 16 KB pages go back
   to the OS (with the RAM file under the board, as holes: they read as zero at once), a page with only some
   of its 4 KB quarters stays, a driver listing one page number per 16 KB page works too, and deflate counts. */
static void put_pfns(uint64_t buf, const uint32_t *pfn, int n) { memcpy(ram(buf), pfn, 4u * n); }

static void test_virtio_balloon(void) {
    int slot = (int)find_slot(0x1af4, 0x1045, 0);
    check("virtio-balloon enumerated (HV_BALLOON)", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32 || !board.balloon) return;
    HvVirtioBalloon *b = board.balloon;
    check("balloon has the RAM file", b->ram_fd >= 0, 1);
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x300000;
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x1000000);
    uint64_t inq = ring, deq = ring + 0x4000, list = VMAPPLE_MEM + 0x1800000, pages = VMAPPLE_MEM + 0x2000000;
    rd8(bar + 0x1000); /* clear the ISR */
    hv_virtio_balloon_set_target(b, 1 << 20);
    hv_virtio_balloon_poll(b);
    check("num_pages: actual + the 16 KB pages wanted (macOS's)", rd32(bar + 0x2000), 64);
    check("config change in the ISR", rd8(bar + 0x1000) & 2, 2);
    /* three 16 KB pages of 0x5a: the first and third listed whole, the second missing a quarter */
    memset(ram(pages), 0x5a, 3 * 0x4000);
    uint32_t p0 = (uint32_t)(pages >> 12);
    uint32_t pfn[11] = {p0, p0 + 1, p0 + 2, p0 + 3, p0 + 4, p0 + 5, p0 + 7, p0 + 8, p0 + 9, p0 + 10, p0 + 11};
    put_pfns(list, pfn, 11);
    put_desc(inq, 0, list, 44, 0, 0);
    offer(inq, 0);
    wr16(bar + 0x3000, 0);
    check("inflate element used", used_idx(inq), 1);
    check("used length: the bytes of page numbers (macOS counts them)", rd32(inq + 0x2000 + 4 + 4), 44);
    check("num_pages: what the driver will hold, so it stops", rd32(bar + 0x2000), 11);
    wr32(bar + 0x2000 + 4, 11); /* the driver counts them */
    check("two whole pages given back", b->given_back, 2);
    check("the page missing a quarter kept", b->partial, 1);
    check("given-back page reads zero", rd32(pages), 0);
    check("given-back page's end reads zero", rd32(pages + 0x3ffc), 0);
    check("kept page keeps its bytes", rd8(pages + 0x4000), 0x5a);
    check("third page reads zero", rd32(pages + 0x8000), 0);
    /* a driver that lists one page number per 16 KB page (quarter 0 only) */
    memset(ram(pages + 0xc000), 0x77, 2 * 0x4000);
    uint32_t whole[2] = {p0 + 12, p0 + 16};
    put_pfns(list, whole, 2);
    put_desc(inq, 1, list, 8, 0, 0);
    offer(inq, 1);
    wr16(bar + 0x3000, 0);
    check("one number per 16 KB page: both given back", b->given_back, 4);
    check("...and read zero", rd8(pages + 0x10000) | rd8(pages + 0xc000), 0);
    /* the driver says how much it holds */
    check("actual counted", hv_virtio_balloon_actual(b), 11 << 12);
    wr32(bar + 0x2000 + 4, 256);
    check("actual read back", hv_virtio_balloon_actual(b), 1 << 20);
    check("num_pages stays the host's", (wr32(bar + 0x2000, 7), rd32(bar + 0x2000)), 13);
    hv_virtio_balloon_poll(b);
    check("a step under way: nothing new asked", rd32(bar + 0x2000), 13);
    hv_virtio_balloon_set_target(b, 0);
    hv_virtio_balloon_poll(b);
    check("resting after the driver counted pages: nothing asked", rd32(bar + 0x2000), 13);
    b->counted_at = 0; /* rested */
    hv_virtio_balloon_poll(b);
    check("less wanted: nothing asked (macOS never gives pages back)", rd32(bar + 0x2000), 256);
    wr32(bar + 0x2000 + 4, 256);
    b->counted_at = 0;
    hv_virtio_balloon_set_target(b, 1 << 20);
    hv_virtio_balloon_poll(b);
    check("holds what is wanted: num_pages = actual", rd32(bar + 0x2000), 256);
    /* deflate the first page */
    put_pfns(list, pfn, 4);
    put_desc(deq, 0, list, 16, 0, 0);
    offer(deq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("deflate element used", used_idx(deq), 1);
    check("deflated page taken back", b->taken_back, 1);
    check("page numbers outside RAM ignored", b->out_of_ram, 0);
    /* the Mac restarts: the driver resets the device and has all its memory again */
    uint8_t st = rd8(bar + 0x14);
    wr8(bar + 0x14, 0);
    hv_virtio_balloon_poll(b);
    check("restart: actual cleared", hv_virtio_balloon_actual(b), 0);
    check("restart: nothing wanted", b->target, 0);
    wr8(bar + 0x14, st);
    /* anonymous RAM (the phone's): pages are marked reusable */
    HvVirtioBalloon *a = hv_virtio_balloon_create(&m, board.pcie, board.ram, VMAPPLE_MEM, RAM_SIZE, -1);
    int aslot = (int)find_slot(0x1af4, 0x1045, 1);
    uint64_t abar = VMAPPLE_PCIE_MMIO + 0x380000;
    uint64_t aring = setup_virtio(aslot, abar, VMAPPLE_MEM + 0x1100000);
    put_pfns(list + 0x1000, pfn, 4);
    put_desc(aring, 0, list + 0x1000, 16, 0, 0);
    offer(aring, 0);
    wr16(abar + 0x3000, 0);
    check("anonymous: page given back", a->given_back, 1);
    check("anonymous: madvise did not fail", a->failed, 0);

    /* MSI-X (what macOS uses: it hears of config changes no other way): table entry 0 -> the GIC's MSI frame */
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    uint8_t cap = rd8(cfg + 0x34), msix = 0;
    while (cap) {
        if (rd8(cfg + cap) == 0x11) msix = cap;
        cap = rd8(cfg + cap + 1);
    }
    check("MSI-X capability", msix != 0, 1);
    check("MSI-X: three vectors", (rd16(cfg + msix + 2) & 0x7ff) + 1, 3);
    check("capabilities apart", check_caps(slot), msix);
    check("MSI-X table in BAR 4", rd32(cfg + msix + 4) & 7, 4);
    uint64_t table = bar + (rd32(cfg + msix + 4) & ~7u);
    const int intid = VMAPPLE_MSI_BASE + 5;
    wr32(table + 0, (uint32_t)(VMAPPLE_GIC_MSI + 0x40));
    wr32(table + 4, 0);
    wr32(table + 8, (uint32_t)intid);
    wr32(table + 12, 0); /* unmasked */
    wr16(bar + 0x10, 0); /* config vector 0 */
    check("config vector set", rd16(bar + 0x10), 0);
    wr16(bar + 0x10 + 0x6, 0); /* queue_select 0 */
    wr16(bar + 0x1a, 0);
    check("queue vector set", rd16(bar + 0x1a), 0);
    wr16(bar + 0x10, 9);
    check("a vector past the table: NO_VECTOR", rd16(bar + 0x10), 0xffff);
    wr16(bar + 0x10, 0);
    wr16(cfg + msix + 2, 0x8000); /* enable */
    board.gic->latch[intid] = 0;
    check("not pending before", board.gic->latch[intid], 0);
    hv_virtio_balloon_set_target(b, 1 << 21);
    hv_virtio_balloon_poll(b);
    check("config change: the message reached the GIC", board.gic->latch[intid], 1);
    board.gic->latch[intid] = 0;
    wr32(table + 12, 1); /* masked: held as pending */
    hv_virtio_balloon_set_target(b, 1 << 22);
    hv_virtio_balloon_poll(b);
    check("masked: not sent", board.gic->latch[intid], 0);
    check("masked: pending bit", rd32(table + 0x400) & 1, 1);
    wr32(table + 12, 0);
    check("unmasked: sent", board.gic->latch[intid], 1);
    board.gic->latch[intid] = 0;
}

/* FIPS-197 appendix C.1: AES-128, key 000102..0f, plaintext 00112233..ff. */
static void test_aes(void) {
    const uint64_t fifo = VMAPPLE_AES_1 + 0x200, src = VMAPPLE_MEM + 0x500000, dst = src + 0x100;
    static const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                   0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    static const uint8_t ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                   0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    memcpy(ram(src), pt, 16);
    check("aes status at reset", rd32(VMAPPLE_AES_1 + 0x0c), 0x3f80);
    wr32(fifo, 1u << 28 | 1u << 20); /* KEY: context 0, AES-128, encrypt, ECB */
    for (int i = 0; i < 4; i++) wr32(fifo, 0x03020100u + 0x04040404u * (uint32_t)i);
    wr32(fifo, 5u << 28 | 16); /* DATA: 16 bytes */
    wr32(fifo, 0);
    wr32(fifo, (uint32_t)src);
    wr32(fifo, (uint32_t)dst);
    check("aes-128 ECB known answer", memcmp(ram(dst), ct, 16), 0);
    wr32(VMAPPLE_AES_1 + 0x1c, 1u << 5);
    wr32(fifo, 8u << 28 | 1u << 27 | 0x42); /* FLAG with interrupt */
    check("aes flag raises SPI 0x12", board.gic->level[32 + VMAPPLE_IRQ_AES], 1);
    check("aes flag info", rd32(VMAPPLE_AES_1 + 0x30), 0x42);
    wr32(VMAPPLE_AES_1 + 0x18, 1u << 5);
    check("aes interrupt cleared", board.gic->level[32 + VMAPPLE_IRQ_AES], 0);
}

static char uart_out[128];
static int uart_n;
static void capture_uart(void *opaque, uint8_t c) {
    (void)opaque;
    if (uart_n < (int)sizeof uart_out - 1) uart_out[uart_n++] = (char)c;
}

/* Model the time spent servicing devices after CPU 0 read its timer.
   The deadline has passed by the time WFI considers parking the thread. */
static uint64_t elapsed_timer(HvMachine *vm, HvCpu *c) {
    (void)vm;
    c->pc_state->irq_line = c->pc_state->fiq_line = 0;
    return hv_counter() - 1;
}

static uint64_t near_timer(HvMachine *vm, HvCpu *c) {
    (void)vm;
    c->pc_state->irq_line = c->pc_state->fiq_line = 0;
    return hv_counter() + 24000; /* one millisecond */
}

static void test_guest_programs(void) {
    static HvCpu init;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)devices_programs_begin, devices_programs_finish - devices_programs_begin,
                       (void *)devices_programs_begin, 1);
    static const TestProgram timer = TEST_PROGRAM(p_timer_irq), uart = TEST_PROGRAM(p_uart);

    /* Fresh GIC state for the guest to configure. */
    HvGic *g = board.gic;
    memset(g->enabled, 0, sizeof g->enabled);
    memset(g->cpu[0].enabled, 0, sizeof g->cpu[0].enabled);
    g->ctlr = 0;
    g->cpu[0].igrpen1 = 0;
    g->cpu[0].waker = 6;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 3, VMAPPLE_MEM + 0x10000);
    static const TestProgram elapsed = TEST_PROGRAM(p_elapsed_timer);
    uint64_t (*tick)(HvMachine *, HvCpu *) = m.tick;
    m.tick = elapsed_timer;
    uint64_t sleeps = m.percpu[0].stats.wfi;
    if (run_jit(&m, &elapsed, &init, &cpu, NULL) == 0) {
        check("WFI passes an elapsed timer", cpu.x[15], 42);
        check("elapsed timer does not park for the fallback timeout", m.percpu[0].stats.wfi, sleeps);
    } else failures++;
    /* A deliberately oversized spin budget must not mask a nearer timer.
       Allow plenty of slack for preemption on a shared test machine. */
    int saved_spin = hv_knob[HV_K_WFI_SPIN];
    hv_knob[HV_K_WFI_SPIN] = 100000;
    m.tick = near_timer;
    m.percpu[0].wake_pending = 0;
    uint64_t spun = hv_counter();
    if (run_jit(&m, &elapsed, &init, &cpu, NULL) == 0) {
        check("WFI stops spinning by the deadline", hv_counter() - spun < 24000 * 50, 1);
        check("WFI resumes after the short timer", cpu.x[15], 42);
    } else failures++;
    hv_knob[HV_K_WFI_SPIN] = saved_spin;
    m.tick = tick;
    uint64_t t0 = hv_counter();
    if (run_jit(&m, &timer, &init, &cpu, NULL) == 0) {
        check("timer IRQ INTID", cpu.x[20], 27);
        check("one IRQ", cpu.x[21], 1);
        check("waited about 1 ms (counter delta >= 24000)", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("not absurdly long (< 50 ms)", hv_counter() - t0 < 24000 * 50, 1);
        check("no stray exceptions", cpu.x[23], 0);
        check("RPR idle after EOI", cpu.x[12], 0xff);
    } else {
        failures++;
    }

    /* A pending interrupt must reach the dispatcher even with a warm chain to the next DAIFSet. */
    static const TestProgram unmask[] = {TEST_PROGRAM(p_unmask_irq), TEST_PROGRAM(p_unmask_fiq)};
    for (unsigned i = 0; i < sizeof unmask / sizeof unmask[0]; i++) {
        if (run_jit(&m, &unmask[i], &init, &cpu, NULL) == 0) {
            check("masked timer pending before unmask", cpu.x[11], i ? HV_PSTATE_F : HV_PSTATE_I);
            check(unmask[i].name, cpu.x[21], 1);
            check("unmasked interrupt is the timer", cpu.x[20], 27);
            check("timer line clear after handler", cpu.x[12], 0);
            check("no stray exceptions on unmask", cpu.x[23], 0);
        } else failures++;
    }

    /* A masked timer interrupt seen by polling ISR_EL1, with no tick in between. */
    static const TestProgram poll = TEST_PROGRAM(p_timer_poll), wfe = TEST_PROGRAM(p_timer_wfe), stream = TEST_PROGRAM(p_wfe_stream);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 5, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &poll, &init, &cpu, NULL) == 0) {
        check("polled ISR_EL1 shows the masked timer IRQ", cpu.x[0], 1u << 7);
        check("the pending IRQ is the timer's (INTID 27)", cpu.x[15], 27);
        check("not before the timer (counter delta >= 24000)", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("ISR_EL1 clear once the timer is off", cpu.x[12], 0);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 6, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &wfe, &init, &cpu, NULL) == 0) {
        check("WFE loop sees the masked timer IRQ", cpu.x[0], 1u << 7);
        check("WFE loop waited for the timer", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("WFE loop soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("WFE waited in place for the timer (fewer than 8 WFEs)", cpu.x[14] < 8, 1);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    static const TestProgram isr_wait = TEST_PROGRAM(p_isr_poll_wait);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 6, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &isr_wait, &init, &cpu, NULL) == 0) {
        check("ISR_EL1 poll sees the masked timer IRQ", cpu.x[0], 1u << 7);
        check("ISR_EL1 poll waited for the timer", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("ISR_EL1 poll soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("an empty ISR_EL1 read waits as WFE would (fewer than 8 polls)", cpu.x[14] < 8, 1);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 7, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &stream, &init, &cpu, NULL) == 0)
        check("1000 unmonitored WFEs take under 20 ms", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
    else
        failures++;

    board.uart->output = capture_uart;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 4, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &uart, &init, &cpu, NULL) == 0) {
        check("UART output", strcmp(uart_out, "hello from the guest\n"), 0);
        check("PL011 PeriphID0", cpu.x[4], 0x11);
    } else {
        failures++;
    }
}

/* Run after the uniprocessor tests, with a second CPU attached to the same GIC. */
static void test_gic_routing(void) {
    static HvCpu second;
    hv_cpu_reset_index(&second, &m, 1);
    second.mpidr = 1;
    HvCpu *cpus[] = {&cpu, &second};
    wr32(VMAPPLE_GIC_DIST, 2);
    for (int i = 32; i < HV_GIC_NUM_IRQS; i += 32)
        wr32(VMAPPLE_GIC_DIST + 0x180 + i / 8, UINT32_MAX);
    for (int c = 0; c < 2; c++) {
        uint64_t bank = VMAPPLE_GIC_REDIST + (c << 17) + 0x10000;
        wr32(bank + 0x180, UINT32_MAX);
        wr32(bank + 0x80, 1u << 5);
        wr32(bank + 0x100, 1u << 5);
        m.icc_write(&m, cpus[c], ICC_PMR, 0xff);
        m.icc_write(&m, cpus[c], ICC_IGRPEN1, 1);
    }
    m.icc_write(&m, &cpu, ICC_SGI1R, 5ull << 24 | 3);
    check("SGI reaches both named targets", m.percpu[0].irq_line && m.percpu[1].irq_line, 1);
    check("second CPU acknowledges its SGI", m.icc_read(&m, &second, ICC_IAR1), 5);
    m.icc_write(&m, &second, ICC_EOIR1, 5);
    check("first CPU still has its SGI", m.percpu[0].irq_line, 1);
    check("second CPU finished its SGI", m.percpu[1].irq_line, 0);
    check("first CPU acknowledges its SGI", m.icc_read(&m, &cpu, ICC_IAR1), 5);
    m.icc_write(&m, &cpu, ICC_EOIR1, 5);

    const uint64_t route = VMAPPLE_GIC_DIST + 0x6000 + 8 * 48;
    wr32(VMAPPLE_GIC_DIST + 0x84, 1u << 16);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 16);
    for (int split = 0; split <= 1; split++) {
        wr64(route, 0);
        m.icc_write(&m, &second, ICC(3, 0, 12, 12, 4), split << 1);
        hv_gicv3_set_irq(board.gic, 48, 1);
        check("pending SPI starts on first CPU", m.percpu[0].irq_line, 1);
        wr64(route, 1);
        check("pending SPI leaves old route", m.percpu[0].irq_line, 0);
        check("pending SPI raises new route", m.percpu[1].irq_line, 1);
        check("second CPU acknowledges SPI", m.icc_read(&m, &second, ICC_IAR1), 48);
        wr64(route, 0);
        check("active SPI stays masked on new route", m.percpu[0].irq_line, 0);
        m.icc_write(&m, &second, ICC_EOIR1, 48);
        if (split) {
            check("priority drop keeps SPI active", m.percpu[0].irq_line, 0);
            m.icc_write(&m, &second, ICC(3, 0, 12, 11, 1), 48);
        }
        check("deactivation exposes level on new route", m.percpu[0].irq_line, 1);
        hv_gicv3_set_irq(board.gic, 48, 0);
    }

    /* A private line (the virtual timer, PPI 27) moves its own CPU's interrupt line and no other's. */
    for (int c = 0; c < 2; c++) {
        uint64_t bank = VMAPPLE_GIC_REDIST + (c << 17) + 0x10000;
        wr32(bank + 0x80, 1u << 5 | 1u << 27);
        wr32(bank + 0x100, 1u << 27);
    }
    wr64(route, 0);
    hv_gicv3_set_irq(board.gic, 48, 1);
    check("SPI holds the first CPU's line", m.percpu[0].irq_line, 1);
    check("second CPU starts quiet", m.percpu[1].irq_line, 0);
    hv_gicv3_set_ppi(board.gic, 1, 27, 1);
    check("second CPU's timer raises its line", m.percpu[1].irq_line, 1);
    check("first CPU keeps its SPI line", m.percpu[0].irq_line, 1);
    hv_gicv3_set_ppi(board.gic, 1, 27, 0);
    check("second CPU's timer drops its line", m.percpu[1].irq_line, 0);
    check("first CPU's line stays up", m.percpu[0].irq_line, 1);
    hv_gicv3_set_irq(board.gic, 48, 0);
    check("first CPU's line drops with its SPI", m.percpu[0].irq_line, 0);
    hv_gicv3_set_ppi(board.gic, 0, 27, 1);
    check("first CPU's timer raises its line", m.percpu[0].irq_line, 1);
    check("second CPU stays quiet", m.percpu[1].irq_line, 0);
    check("first CPU acknowledges its timer", m.icc_read(&m, &cpu, ICC_IAR1), 27);
    m.icc_write(&m, &cpu, ICC_EOIR1, 27);
    hv_gicv3_set_ppi(board.gic, 0, 27, 0);
    check("first CPU's timer line clears", m.percpu[0].irq_line, 0);
}

/* The second CPU from test_gic_routing has its virtual timer enabled in the GIC. */
static void test_isr_spin(void) {
    HvCpu *c = m.cpus[1];
    const uint32_t isr = 0xd538c100; /* mrs x0, isr_el1 */
    FILE *log = tmpfile();
    int saved = dup(STDERR_FILENO), interval = m.stats_interval;
    if (!log || saved < 0 || dup2(fileno(log), STDERR_FILENO) < 0) exit(1);
    c->cntv_ctl = 1;
    c->timer_due = m.timer_tick(&m, c);
    m.stats_interval = 0;
    for (int i = 0; i < 2048; i++) hv_sysreg_mrs(c, isr, 0x1000);
    m.stats_interval = 1;
    uint64_t waits = c->pc_state->stats.isr_waits;
    for (int i = 0; i < 1023; i++) {
        hv_sysreg_mrs(c, isr, 0x2000);
        hv_sysreg_mrs(&cpu, isr, 0x3000); /* another CPU's empty reads cannot end this burst */
    }
    hv_sysreg_mrs(c, isr, 0x2004); /* only the threshold read should be reported */
    for (int i = 0; i < 2048; i++) hv_sysreg_mrs(c, isr, 0x2008);
    check("pending ISR reads never wait", c->pc_state->stats.isr_waits, waits);
    c->daif &= ~HV_PSTATE_I;
    check("diagnostic left timer IRQ pending", hv_check_interrupts(c), 1);
    hv_sysreg_mrs(c, isr, 0x4000);
    check("interrupt restarts the pending count", c->pc_state->isr_pending, 1);
    /* A second run immediately after the interrupt belongs to the same burst. */
    for (int i = 0; i < 1024; i++) hv_sysreg_mrs(c, isr, 0x4000);
    c->cntv_ctl = 0;
    c->timer_due = m.timer_tick(&m, c);
    hv_sysreg_mrs(c, isr, 0x5000);
    check("empty read between bursts", c->x[0], 0);
    /* Start a separate burst with a group 0 timer, as on a Mac. */
    c->pc_state->isr_last_spin -= HV_CNTFRQ;
    wr32(VMAPPLE_GIC_DIST, 3);
    wr32(VMAPPLE_GIC_REDIST + 0x20000 + 0x10000 + 0x80, 1u << 5);
    m.icc_write(&m, c, ICC(3, 0, 12, 12, 6), 1);
    m.icc_write(&m, c, ICC_PMR, 0xf0);
    c->daif &= ~HV_PSTATE_I;
    c->cntv_ctl = 1;
    c->timer_due = m.timer_tick(&m, c);
    for (int i = 0; i < 1024; i++) hv_sysreg_mrs(c, isr, 0x6000);
    check("diagnostic left timer FIQ pending", c->pc_state->fiq_line, 1);
    c->cntv_ctl = 0;
    c->timer_due = m.timer_tick(&m, c);
    m.stats_interval = interval;
    fflush(stderr);
    if (dup2(saved, STDERR_FILENO) < 0) exit(1);
    close(saved);
    rewind(log);
    char line[512];
    check("one report on the spinning CPU", fgets(line, sizeof line, log) && strstr(line, "ISR_EL1 spin: cpu 1 pc 2004, 1024 pending reads") &&
          strstr(line, "IRQ=1 FIQ=0 DAIF=0x3c0 PMR=0xff INTID=27") && strstr(line, "CNTV_CVAL=0 CNTV_CTL=0x5"), 1);
    check("second burst reports FIQ", fgets(line, sizeof line, log) && strstr(line, "cpu 1 pc 6000") &&
          strstr(line, "IRQ=0 FIQ=1 DAIF=0x340 PMR=0xf0 INTID=27"), 1);
    check("no repeat reports", fgets(line, sizeof line, log) == NULL, 1);
    fclose(log);
}

static void test_gic_private_sources(void) {
    uint64_t bank = VMAPPLE_GIC_REDIST + 0x10000;
    wr32(bank + 0x80, UINT32_MAX);
    wr32(bank + 0x100, UINT32_MAX);
    wr32(bank + 0xc04, 0); /* all PPIs level-triggered */
    for (int id = 0; id < 32; id++) {
        wr32(bank + 0x200, 1u << id);
        check("private software-pending ID", m.icc_read(&m, &cpu, ICC_IAR1), id);
        m.icc_write(&m, &cpu, ICC_EOIR1, id);
        check("private latch consumed", m.percpu[0].irq_line, 0);
    }
    for (int id = 16; id < 32; id++) {
        hv_gicv3_set_ppi(board.gic, 0, id, 1);
        check("asserted PPI with no latch", m.icc_read(&m, &cpu, ICC_IAR1), id);
        m.icc_write(&m, &cpu, ICC_EOIR1, id);
        check("level PPI repends", m.percpu[0].irq_line, 1);
        hv_gicv3_set_ppi(board.gic, 0, id, 0);
        check("deasserted PPI clears", m.percpu[0].irq_line, 0);
    }
}

/* Efficiency cores: input keeps the CPUs fast for its hold; with none, they go slow unless busy beyond what the
   efficiency cores carry, and come back only after settling below the lower mark. */
static void test_qos_policy(void) {
    uint64_t s = 24000000ull;
    const uint64_t ms = 24000;
    HvQos events = {.on = 1, .hold = 3 * s, .want = HV_QOS_SLOW, .apply = HV_QOS_POINTER};
    hv_qos_boost(&events, s);
    check("qos: input gets the full hold", events.input_until, 4 * s);
    check("qos: input promoted immediately", events.want == HV_QOS_FAST && events.apply == HV_QOS_FAST, 1);
    hv_qos_boost(&events, 2 * s);
    check("qos: new input renews the full hold", events.input_until, 5 * s);
    hv_qos_boost(&events, 1500 * ms);
    check("qos: a late callback cannot shorten the hold", events.input_until, 5 * s);
    events.hold = 300 * ms;
    hv_qos_boost(&events, 6 * s);
    check("qos: explicit hold respected", events.input_until, 6300 * ms);
    HvQos q = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_FAST, .grace_until = 5 * s};
    check("qos: idle start stays fast", hv_qos_decide(&q, 1 * s, 0.5, 0.0, 0), HV_QOS_FAST);
    check("qos: for the start, not input", (uint64_t)q.why, 2);
    check("qos: input during the start", (hv_qos_decide(&q, 2 * s, 0.5, 0.0, 1), (uint64_t)q.why), 0);
    check("qos: busy start stays fast", hv_qos_decide(&q, 4 * s, 4.5, 0.0, 0), HV_QOS_FAST);
    check("qos: busy start is still the start", (uint64_t)q.why, 2);
    check("qos: busy after the start stays fast", hv_qos_decide(&q, 6 * s, 2.0, 0.0, 0), HV_QOS_FAST);
    check("qos: for load", (uint64_t)q.why, 1);
    check("qos: not before settling", hv_qos_decide(&q, 7 * s, 1.0, 0.0, 0), HV_QOS_FAST);
    check("qos: settled goes slow", hv_qos_decide(&q, 9 * s, 1.0, 0.0, 0), HV_QOS_SLOW);
    check("qos: light load stays slow", hv_qos_decide(&q, 10 * s, 3.5, 0.0, 0), HV_QOS_SLOW);
    check("qos: input goes fast", hv_qos_decide(&q, 11 * s, 0.2, 0.0, 1), HV_QOS_FAST);
    check("qos: for input", (uint64_t)q.why, 0);
    check("qos: idle during input stays fast", hv_qos_decide(&q, 13 * s, 0.2, 0.0, 1), HV_QOS_FAST);
    check("qos: idle long enough after input goes slow", hv_qos_decide(&q, 14 * s, 0.2, 0.0, 0), HV_QOS_SLOW);
    check("qos: heavy load goes fast", hv_qos_decide(&q, 20 * s, 4.2, 0.0, 0), HV_QOS_FAST);
    check("qos: moderate load stays fast", hv_qos_decide(&q, 25 * s, 2.0, 0.0, 0), HV_QOS_FAST);
    check("qos: low but not settled", hv_qos_decide(&q, 26 * s, 1.2, 0.0, 0), HV_QOS_FAST);
    check("qos: busy again restarts settling", hv_qos_decide(&q, 27 * s, 1.6, 0.0, 0), HV_QOS_FAST);
    check("qos: low again, not settled", hv_qos_decide(&q, 28 * s, 1.2, 0.0, 0), HV_QOS_FAST);
    check("qos: settled again goes slow", hv_qos_decide(&q, 30 * s, 1.2, 0.0, 0), HV_QOS_SLOW);
    /* A restore's short start (issue #36): idle past it, slow after settling; busy past it, fast for load. */
    HvQos w = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_FAST, .grace_until = 5 * s};
    check("qos restore: idle start stays fast", hv_qos_decide(&w, 1 * s, 0.4, 0.1, 0), HV_QOS_FAST);
    check("qos restore: idle start, settled, still fast", hv_qos_decide(&w, 4 * s, 0.4, 0.1, 0), HV_QOS_FAST);
    check("qos restore: idle past the start goes slow at once", hv_qos_decide(&w, 5 * s, 0.4, 0.1, 0), HV_QOS_SLOW);
    HvQos x = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_FAST, .grace_until = 5 * s};
    check("qos restore: catching up past the start stays fast", (hv_qos_decide(&x, 4 * s, 2.5, 0.3, 0), hv_qos_decide(&x, 6 * s, 2.5, 0.3, 0)), HV_QOS_FAST);
    check("qos restore: for load", (uint64_t)x.why, 1);
    check("qos restore: then settled goes slow", (hv_qos_decide(&x, 7 * s, 1.0, 0.3, 0), hv_qos_decide(&x, 9 * s, 1.0, 0.3, 0)), HV_QOS_SLOW);
    /* A foreground thread filling a CPU: back from slow at once, held fast until it drops below thread_keep. */
    HvQos r = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_SLOW};
    check("qos thread: a thread at half a CPU stays slow", hv_qos_decide(&r, 1 * s, 0.8, 0.5, 0), HV_QOS_SLOW);
    check("qos thread: a thread filling a CPU goes fast", hv_qos_decide(&r, 2 * s, 1.0, 0.95, 0), HV_QOS_FAST);
    check("qos thread: for load", (uint64_t)r.why, 1);
    check("qos thread: held while above keep", hv_qos_decide(&r, 10 * s, 0.6, 0.4, 0), HV_QOS_FAST);
    check("qos thread: below keep, not settled", hv_qos_decide(&r, 11 * s, 0.6, 0.2, 0), HV_QOS_FAST);
    check("qos thread: below keep and settled goes slow", hv_qos_decide(&r, 13 * s, 0.6, 0.2, 0), HV_QOS_SLOW);
    hv_qos_decide(&r, 14 * s, 0.6, 0.92, 1);
    check("qos thread: filling a CPU while fast holds it", hv_qos_decide(&r, 30 * s, 0.6, 0.5, 0), HV_QOS_FAST);
    /* Pointer moves alone (HV_EFFICIENCY_POINTER): the pointer class from slow, fast once the Mac works. */
    HvQos u = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_SLOW};
    check("qos pointer: idle and pointing takes the pointer class", hv_qos_apply(&u, 1 * s, 0.3, 0.1, 0, 1), HV_QOS_POINTER);
    check("qos pointer: still slow underneath", u.want, HV_QOS_SLOW);
    check("qos pointer: idle without pointing is slow", hv_qos_apply(&u, 2 * s, 0.3, 0.1, 0, 0), HV_QOS_SLOW);
    check("qos pointer: pointing while busy goes fast", hv_qos_apply(&u, 3 * s, 1.6, 0.4, 0, 1), HV_QOS_FAST);
    check("qos pointer: pointing as the work stops, not settled", hv_qos_apply(&u, 6 * s, 0.4, 0.1, 0, 1), HV_QOS_FAST);
    check("qos pointer: then pointing over a settled idle Mac", hv_qos_apply(&u, 9 * s, 0.4, 0.1, 0, 1), HV_QOS_POINTER);
    check("qos pointer: a click goes fast", hv_qos_apply(&u, 10 * s, 0.4, 0.1, 1, 1), HV_QOS_FAST);
    check("qos pointer: a busy thread goes fast", (hv_qos_apply(&u, 20 * s, 0.4, 0.1, 0, 0), hv_qos_apply(&u, 21 * s, 0.9, 0.95, 0, 1)), HV_QOS_FAST);
    /* The guest thread's QoS: thep_qos (effective_policy bits 16..14) when set, else from the base priority. */
    check("guest qos: background policy", (uint64_t)hv_guest_qos(2u << 14 | 0x6, 81), 2);
    check("guest qos: utility policy", (uint64_t)hv_guest_qos(3u << 14, 4), 3);
    check("guest qos: user interactive policy", (uint64_t)hv_guest_qos(6u << 14, 4), 6);
    check("guest qos: none, kernel thread priority", (uint64_t)hv_guest_qos(0x6, 81), 6);
    check("guest qos: none, priority 37", (uint64_t)hv_guest_qos(0, 37), 5);
    check("guest qos: none, priority 31", (uint64_t)hv_guest_qos(0, 31), 4);
    check("guest qos: none, priority 30", (uint64_t)hv_guest_qos(0, 30), 3);
    check("guest qos: none, priority 20", (uint64_t)hv_guest_qos(0, 20), 3);
    check("guest qos: none, priority 4", (uint64_t)hv_guest_qos(0, 4), 2);
    check("guest qos: none, priority 0", (uint64_t)hv_guest_qos(0, 0), 1);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (hv_machine_init(&m, 4 << 20) != 0) return 1;
    char root_path[1024], aux_path[1024];
    snprintf(root_path, sizeof root_path, "%s/hv-test-root.img", work_dir());
    snprintf(aux_path, sizeof aux_path, "%s/hv-test-aux.img", work_dir());
    if (make_disk(root_path, 1 << 20, 1) || make_disk(aux_path, 256 << 10, 2)) {
        printf("cannot create test disks in %s\n", work_dir());
        return 1;
    }
    static HvDisk root, aux;
    hv_disk_open(&root, root_path, 0, 0);
    hv_disk_open(&aux, aux_path, 16384, 0); /* as with auxiliary.bin: skip the 16 KB header */
    HvCfgParams cfg = {.nr_cpus = 1, .ecid = 0x1234, .mac_en0 = {2, 0, 0, 0x12, 0x34, 0x56}};
    /* The balloon, over guest RAM in a file (holes read as zero at once) */
    char ram_path[1024];
    snprintf(ram_path, sizeof ram_path, "%s/hv-test-ram", work_dir());
    setenv("HV_BALLOON", "0", 1);
    setenv("HV_BATTERY", "37,charging", 1);
    setenv("HV_RAM_FILE", ram_path, 1);
    setenv("HV_RAM_NO_LEDGER", "1", 1);
    setenv("HV_RAM_NO_PREFAULT", "1", 1);
    /* A shared folder: a file, a subfolder and a link that points out of it. */
    char share[1024], path[1100];
    snprintf(share, sizeof share, "%s/hv-test-share-XXXXXX", work_dir());
    if (!mkdtemp(share)) return 1;
    snprintf(path, sizeof path, "%s/hello.txt", share);
    int hf = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (hf < 0 || write(hf, "hello, mac", 10) != 10) return 1;
    close(hf);
    snprintf(path, sizeof path, "%s/sub", share);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/out", share);
    symlink("/etc", path);
    hv_virtio_fs_set_folder(share);
    static const uint8_t mac[6] = {2, 0, 0, 0x12, 0x34, 0x56};
    if (hv_vmapple_create(&board, &m, &cpu, RAM_SIZE, &root, &aux, &cfg, mac) != 0) return 1;
    hv_vmapple_reset_cpu(&board);
    check("reset pc", cpu.pc, VMAPPLE_FIRMWARE);
    check("aux disk skips its 16 KB header", aux.size, (256 << 10) - 16384);

    test_gic();
    test_simple_devices();
    test_bdif(&root, &aux);
    test_virtio_blk(&aux);
    test_virtio_fs(share);
    test_virtio_net();
    test_mouse_report();
    test_virtio_balloon();
    test_virtio_power();
    test_aes();
    test_qos_policy();
    /* MSI frame: valid type register, doorbell pends the INTID */
    check("msi type valid", rd32(VMAPPLE_GIC_MSI + 8) >> 31, 1);
    check("msi base", (rd32(VMAPPLE_GIC_MSI + 8) >> 16) & 0x1fff, VMAPPLE_MSI_BASE);
    wr32(VMAPPLE_GIC_MSI + 0x40, VMAPPLE_MSI_BASE + 3);
    check("msi doorbell pends the INTID", board.gic->latch[VMAPPLE_MSI_BASE + 3], 1);
    /* PL061: the power button, as macOS sets it up (only the power pin unmasked, rising edge) */
    const unsigned pwr = 1u << HV_PL061_POWER_PIN;
    wr32(VMAPPLE_GPIO + 0x40c, pwr); /* IEV: rising edge */
    wr32(VMAPPLE_GPIO + 0x410, pwr);
    check("gpio PeriphID0", rd32(VMAPPLE_GPIO + 0xfe0), 0x61);
    hv_pl061_set_input(board.gpio, 3, 1);
    check("gpio masked pin raises nothing", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 0);
    hv_pl061_set_input(board.gpio, 3, 0);
    wr32(VMAPPLE_GPIO + 0x41c, 0xff);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 1);
    check("gpio power pin reads high", rd32(VMAPPLE_GPIO + (pwr << 2)), pwr);
    check("gpio edge raises SPI 5", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 1);
    wr32(VMAPPLE_GPIO + 0x41c, pwr);
    check("gpio interrupt cleared", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 0);
    hv_pl061_set_input(board.gpio, HV_PL061_POWER_PIN, 0);
    check("gpio release (falling edge) raises nothing", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 0);
    check("gpio power pin reads low", rd32(VMAPPLE_GPIO + (pwr << 2)), 0);
    test_guest_programs();
    test_gic_routing();
    test_isr_spin();
    test_gic_private_sources();
    test_gpu_task_pages();
    test_scroll_pair();
    test_input_release();
    test_xhci_remote_wake();
    test_xhci_port_reset();
    test_sound_wakes();

    hv_disk_close(&root);
    hv_disk_close(&aux);
    unlink(root_path);
    unlink(aux_path);
    const char *made[] = {"sub/moved.txt", "sub/lnk", "out", "hello.txt", NULL};
    for (int i = 0; made[i]; i++) {
        snprintf(path, sizeof path, "%s/%s", share, made[i]);
        unlink(path);
    }
    snprintf(path, sizeof path, "%s/sub", share);
    rmdir(path);
    rmdir(share);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
