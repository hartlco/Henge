/* The panel receives clipboard actions by UIO interrupt. wl-clipboard
   owns the Wayland selection, even when the panel has no keyboard focus.
   Transfer only plain UTF-8, in memory, and never invoke a command shell. */
#include <glib-unix.h>
#include "helper-wire.h"

static volatile uint32_t *link_registers;
static struct hh_mailbox *mailbox;
static GtkWidget *host_divider, *host_cpu, *battery, *temperature;

static int link_open(void) {
    int fd = open("/dev/henge-helper", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    long page = sysconf(_SC_PAGESIZE);
    void *reg = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (reg == MAP_FAILED || *(volatile uint32_t *)reg != HH_MAGIC) goto error;
    void *area = mmap(NULL, HH_CAPACITY, PROT_READ | PROT_WRITE, MAP_SHARED, fd, page);
    if (area == MAP_FAILED) goto error;
    link_registers = reg;
    mailbox = area;
    return fd;
error:
    if (reg != MAP_FAILED) munmap(reg, page);
    close(fd);
    return -1;
}

static int print_timezone(void) {
    if (link_open() < 0) return 1;
    char zone[sizeof mailbox->timezone], file[sizeof zone + 32];
    memcpy(zone, mailbox->timezone, sizeof zone);
    zone[sizeof zone - 1] = 0;
    if (!*zone || *zone == '/' || strstr(zone, "..") ||
        strspn(zone, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+-/") != strlen(zone))
        return 1;
    snprintf(file, sizeof file, "/usr/share/zoneinfo/%s", zone);
    if (!g_file_test(file, G_FILE_TEST_IS_REGULAR)) return 1;
    puts(zone);
    return 0;
}

typedef struct {
    uint32_t sequence;
    GSubprocess *child;
    GCancellable *cancel;
    guint timeout;
    uint8_t *buffer;
} Selection;

static void selection_done(Selection *task, uint32_t result, size_t length) {
    if (link_registers[HH_SEQUENCE] == task->sequence) {
        if (length) memcpy(mailbox->text, task->buffer, length);
        mailbox->bytes = length;
        mailbox->result = result;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        link_registers[HH_DONE] = task->sequence;
    }
    if (task->timeout) g_source_remove(task->timeout);
    g_clear_object(&task->child);
    g_clear_object(&task->cancel);
    g_free(task->buffer);
    g_free(task);
}

static gboolean timed_out(gpointer user) {
    Selection *task = user;
    task->timeout = 0;
    g_subprocess_force_exit(task->child);
    g_cancellable_cancel(task->cancel);
    return G_SOURCE_REMOVE;
}

static void sent(GObject *process, GAsyncResult *res, gpointer user) {
    Selection *task = user;
    gboolean ok = g_subprocess_communicate_finish(G_SUBPROCESS(process), res, NULL, NULL, NULL) &&
                  g_subprocess_get_successful(task->child);
    selection_done(task, ok ? HH_OK : HH_FAILED, 0);
}

static void received(GObject *stream, GAsyncResult *res, gpointer user) {
    Selection *task = user;
    gsize length = 0;
    uint32_t result = HH_OK;
    if (!g_input_stream_read_all_finish(G_INPUT_STREAM(stream), res, &length, NULL))
        result = HH_FAILED;
    else if (length > HH_TEXT_MAX) {
        g_subprocess_force_exit(task->child);
        result = HH_TOO_LARGE;
    } else if (!length || !g_utf8_validate((const char *)task->buffer, length, NULL))
        result = HH_NO_TEXT;
    selection_done(task, result, result == HH_OK ? length : 0);
}

static void selection_start(uint32_t sequence) {
    Selection *task = g_new0(Selection, 1);
    task->sequence = sequence;
    task->cancel = g_cancellable_new();
    uint32_t operation = link_registers[HH_OPERATION];
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (operation == HH_SEND) {
        size_t n = mailbox->bytes;
        if (!n || n > HH_TEXT_MAX || !g_utf8_validate((const char *)mailbox->text, n, NULL)) goto fail;
        task->child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                       G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL,
                                       "/usr/bin/wl-copy", "--type", "text/plain;charset=utf-8", NULL);
        if (!task->child) goto fail;
        GBytes *bytes = g_bytes_new(mailbox->text, n);
        g_subprocess_communicate_async(task->child, bytes, task->cancel, sent, task);
        g_bytes_unref(bytes);
    } else if (operation == HH_RECEIVE) {
        task->child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                      NULL, "/usr/bin/wl-paste", "--no-newline", "--type", "text", NULL);
        if (!task->child) goto fail;
        task->buffer = g_malloc(HH_TEXT_MAX + 1);
        g_input_stream_read_all_async(g_subprocess_get_stdout_pipe(task->child), task->buffer, HH_TEXT_MAX + 1,
                                      G_PRIORITY_DEFAULT, task->cancel, received, task);
    } else goto fail;
    task->timeout = g_timeout_add(4000, timed_out, task);
    return;
fail:
    selection_done(task, HH_FAILED, 0);
}

static gboolean link_event(gint fd, GIOCondition condition, gpointer unused) {
    (void)unused;
    uint32_t count, one = 1;
    if ((condition & G_IO_IN) && read(fd, &count, sizeof count) == sizeof count) {
        uint32_t sequence = link_registers[HH_SEQUENCE];
        link_registers[HH_ACK] = sequence;
        if (sequence) selection_start(sequence);
        if (write(fd, &one, sizeof one) == sizeof one) return G_SOURCE_CONTINUE;
    }
    link_registers[HH_READY] = 0;
    close(fd);
    return G_SOURCE_REMOVE;
}

static void link_start(void) {
    int fd = link_open();
    if (fd < 0) return;
    g_unix_fd_add(fd, G_IO_IN | G_IO_ERR | G_IO_HUP, link_event, NULL);
    link_registers[HH_READY] = HH_MAGIC;
}

static void host_status(void) {
    uint32_t status = link_registers ? link_registers[HH_STATUS] : 0;
    unsigned level = status & HH_BATTERY, heat = (status >> HH_THERMAL_SHIFT) & 7;
    const char *names[] = {"", "Normal", "Warm", "Serious", "Critical"};
    gboolean have_heat = heat > 0 && heat < G_N_ELEMENTS(names);
    gtk_widget_set_visible(host_divider, status != 0);
    gtk_widget_set_visible(host_cpu, status != 0);
    gtk_widget_set_visible(battery, status && level <= 100);
    gtk_widget_set_visible(temperature, have_heat);
    if (status) label(host_cpu, "Henge CPU    %u%%  ·  100%% per core", status >> HH_CPU_SHIFT);
    if (status && level <= 100)
        label(battery, "Battery    %u%%%s", level, status & HH_CHARGING ? "  ·  Plugged in" : "");
    if (have_heat) label(temperature, "Thermal state    %s", names[heat]);
}
