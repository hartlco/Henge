/* A Wayland panel for the Arch and Omarchy guests. Guest counters come from /proc.
   The optional helper device supplies host status and clipboard requests. */
#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <gtk-layer-shell.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/sysinfo.h>
#include <time.h>
#include <unistd.h>

#include "metal-device.h"
#include "vulkan/protocol.h"

/* A dead client cannot send vkDestroyInstance. Reclaim its native objects
   on the existing panel tick. The driver's OFD lock covers the full client
   lifetime, including opening and closing, so a busy slot is never reset. */
static volatile uint32_t *gpu_regs;
static int gpu_fd = -1;

static gboolean gpu_open(void) {
    long page = sysconf(_SC_PAGESIZE);
    if (page != HVK_PAGE) return FALSE;
    int fd = open(HVK_NAME, O_RDWR | O_CLOEXEC);
    if (fd < 0) return FALSE;
    volatile uint32_t *reg = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (reg == MAP_FAILED || reg[0] != HVK_MAGIC || reg[1] != HVK_EXPECTED) {
        if (reg != MAP_FAILED) munmap((void *)reg, page);
        close(fd);
        return FALSE;
    }
    gpu_regs = reg;
    gpu_fd = fd;
    return TRUE;
}

static void gpu_reclaim(void) {
    if (!gpu_regs) return;
    uint32_t active = gpu_regs[2];
    for (unsigned i = 0; active && i < HVK_CLIENTS; ++i) {
        if (!(active & (1u << i))) continue;
        struct flock l = {.l_type=F_WRLCK, .l_whence=SEEK_SET, .l_start=i, .l_len=1};
        if (fcntl(gpu_fd, F_OFD_SETLK, &l)) continue;
        gpu_regs[HVK_REAP / 4 + i] = HVK_MAGIC;
        l.l_type = F_UNLCK;
        fcntl(gpu_fd, F_OFD_SETLK, &l);
    }
}

static GtkWidget *menu, *cpu_button, *clock_label, *cpu, *ram, *disk, *uptime, *network, *shared, *terminal, *capture;
static GtkWidget *display, *graphics, *info, *terminal_button, *files_button, *editor_button, *browser_button;
static gboolean short_clock;
static gboolean omarchy;

static const char *guest_name(void) {
    return omarchy ? "Omarchy" : "Arch Linux";
}

static const char css[] =
    "* { font-family: 'DejaVu Sans', sans-serif; font-size: 14px; }"
    "#bar { background: #101927; color: #ebf2ff; }"
    "#bar button { border: 0; border-radius: 6px; background: transparent; padding: 3px 11px;"
    " box-shadow: none; text-shadow: none; color: #dce8f8; min-height: 24px; }"
    "#bar button:hover, #bar button:active { background: #2b3c53; }"
    "#bar #brand { font-weight: bold; color: #ffffff; }"
    "#bar #usage { color: #9ddeff; font-feature-settings: 'tnum'; }"
    "#bar separator, #helper separator { background: #36445a; min-height: 1px; min-width: 1px; }"
    "#helper { background: #182336; border: 1px solid #455774; padding: 6px; }"
    "#helper menuitem { color: #fff; padding: 7px 14px; border-radius: 5px; }"
    "#helper menuitem:hover { background: #2265bf; }"
    "#helper menuitem:disabled label { color: #b7c8e0; }"
    "#helper separator { margin: 5px 8px; }"
    "#helper.compact menuitem { padding: 4px 8px; }"
    "#helper.compact separator { margin: 3px 8px; }";

static void error_message(const char *text) {
    GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_WARNING,
                                               GTK_BUTTONS_CLOSE, "%s", text);
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}

static void launch(GtkWidget *widget, gpointer command) {
    (void)widget;
    GError *error = NULL;
    if (!g_spawn_command_line_async(command, &error)) {
        error_message(error->message);
        g_error_free(error);
    }
}

static gboolean share_mounted(void) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return FALSE;
    char line[1024];
    gboolean found = FALSE;
    while (fgets(line, sizeof line, f))
        if (g_str_has_prefix(line, "Henge /home/arch/Shared virtiofs ")) { found = TRUE; break; }
    fclose(f);
    return found;
}

#include "henge-convert.h"

static void captured(GObject *process, GAsyncResult *result, gpointer path) {
    GError *error = NULL;
    if (!g_subprocess_wait_check_finish(G_SUBPROCESS(process), result, &error)) {
        unlink(path);
        error_message(error->message);
        g_error_free(error);
    }
    g_free(path);
}

static gboolean save_capture(gpointer unused) {
    (void)unused;
    if (!share_mounted()) return G_SOURCE_REMOVE;
    GDateTime *now = g_date_time_new_now_local();
    char *path = g_date_time_format(now, omarchy ? "/home/arch/Shared/Omarchy-%Y-%m-%d-%H%M%S-%f.png"
                                                 : "/home/arch/Shared/Arch-%Y-%m-%d-%H%M%S-%f.png");
    g_date_time_unref(now);
    GError *error = NULL;
    GSubprocess *child = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, &error, "/usr/bin/grim", path, NULL);
    if (child) {
        g_subprocess_wait_check_async(child, NULL, captured, path);
        g_object_unref(child);
    } else {
        error_message(error->message);
        g_error_free(error);
        g_free(path);
    }
    return G_SOURCE_REMOVE;
}

static void screenshot(GtkWidget *widget, gpointer unused) {
    (void)widget;
    (void)unused;
    g_timeout_add(250, save_capture, NULL); /* let the menu close first */
}

static void power_off_done(GObject *source, GAsyncResult *result, gpointer widget) {
    GSubprocess *child = G_SUBPROCESS(source);
    GError *error = NULL;
    char *message = NULL;
    if (!g_subprocess_communicate_utf8_finish(child, result, NULL, &message, &error) ||
        !g_subprocess_get_successful(child)) {
        gtk_widget_set_sensitive(widget, TRUE);
        const char *reason = error ? error->message : (message ? g_strstrip(message) : "");
        char *text = g_strdup_printf("%s couldn’t shut down.\n\n%s", guest_name(),
            *reason ? reason : "Try Power in Henge’s floating controls.");
        error_message(text);
        g_free(text);
    }
    g_clear_error(&error);
    g_free(message);
    g_object_unref(widget);
}

static void power_off(GtkWidget *widget, gpointer data) {
    (void)data;
    GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                               GTK_BUTTONS_NONE, "Shut down %s?", guest_name());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog),
                                             "Save your work first. This will return you to Henge.");
    gtk_dialog_add_buttons(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL, "Shut Down", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_CANCEL);
    int response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    if (response != GTK_RESPONSE_ACCEPT) return;

    /* The published images allow the arch user to run sudo, but have no
       desktop authorization agent for logind. Request an orderly poweroff
       without prompting for a password from the panel. */
    GError *error = NULL;
    GSubprocess *child = g_subprocess_new(G_SUBPROCESS_FLAGS_STDERR_PIPE, &error,
        "/usr/bin/sudo", "-n", "/usr/bin/systemctl", "--no-ask-password", "poweroff", NULL);
    if (!child) {
        error_message(error->message);
        g_error_free(error);
        return;
    }
    gtk_widget_set_sensitive(widget, FALSE);
    g_subprocess_communicate_utf8_async(child, NULL, NULL, power_off_done, g_object_ref(widget));
    g_object_unref(child);
}

static GtkWidget *item(const char *text, const char *command) {
    GtkWidget *w = gtk_menu_item_new_with_label(text);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), w);
    if (command) g_signal_connect(w, "activate", G_CALLBACK(launch), (gpointer)command);
    else gtk_widget_set_sensitive(w, FALSE);
    return w;
}

static void separator(void) {
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
}

static void label(GtkWidget *w, const char *format, ...) G_GNUC_PRINTF(2, 3);
static void label(GtkWidget *w, const char *format, ...) {
    va_list args;
    va_start(args, format);
    char *text = g_strdup_vprintf(format, args);
    va_end(args);
    gtk_menu_item_set_label(GTK_MENU_ITEM(w), text);
    g_free(text);
}

#include "henge-link.h"

static GtkWidget *controls;

static void toggle_controls(GtkWidget *widget, gpointer unused) {
    (void)widget;
    (void)unused;
    if (link_registers)
        link_registers[HH_CONTROLS] = link_registers[HH_CONTROLS] == HH_SHOWN ? HH_HIDDEN : HH_SHOWN;
}

/* Keep the preference with this installation. The host swaps only the
   hardware keys, so Hyprland bindings and the touch keyboard stay intact. */
static void toggle_alt_super(GtkCheckMenuItem *item, gpointer path) {
    gboolean swap = gtk_check_menu_item_get_active(item);
    uint32_t mode = swap ? HH_SWAP_LEFT_ALT_SUPER : HH_KEYS_NORMAL;
    if (link_registers[HH_ALT_SUPER] == mode) return;
    GError *error = NULL;
    if (!g_file_set_contents(path, swap ? "1\n" : "0\n", 2, &error)) {
        gtk_check_menu_item_set_active(item, !swap);
        error_message(error->message);
        g_error_free(error);
        return;
    }
    link_registers[HH_ALT_SUPER] = mode;
}

static void add_alt_super(void) {
    if (!omarchy || !link_registers || !link_registers[HH_ALT_SUPER]) return;
    char *path = g_build_filename(g_get_user_config_dir(), "henge-swap-left-alt-super", NULL);
    char *value = NULL;
    gboolean swap = g_file_get_contents(path, &value, NULL, NULL) && !strcmp(value, "1\n");
    g_free(value);
    link_registers[HH_ALT_SUPER] = swap ? HH_SWAP_LEFT_ALT_SUPER : HH_KEYS_NORMAL;
    GtkWidget *w = gtk_check_menu_item_new_with_label("Swap Left Alt and Super");
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(w), swap);
    gtk_widget_set_tooltip_text(w, "Use left Option for Super shortcuts and left Command for Alt. Right Alt stays the same.");
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), w);
    g_object_set_data_full(G_OBJECT(w), "preference", path, g_free);
    g_signal_connect(w, "toggled", G_CALLBACK(toggle_alt_super), path);
}

static void update_menu(void) {
    host_status();
    GdkMonitor *monitor = gdk_display_get_monitor(gdk_display_get_default(), 0);
    if (monitor) {
        GdkRectangle area;
        gdk_monitor_get_geometry(monitor, &area);
        int scale = gdk_monitor_get_scale_factor(monitor);
        label(display, "%s    %d × %d  ·  %d×", getenv("HENGE_METAL") ? "Metal" : "Software",
              area.width * scale, area.height * scale, scale);
    }
    uint32_t state = link_registers ? link_registers[HH_CONTROLS] : 0;
    gtk_widget_set_visible(controls, state == HH_SHOWN || state == HH_HIDDEN);
    label(controls, state == HH_SHOWN ? "Hide Henge Controls" : "Show Henge Controls");
    unsigned long total = 0, available = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemTotal: %lu", &total) == 1) continue;
            if (sscanf(line, "MemAvailable: %lu", &available) == 1) break;
        }
        fclose(f);
    }
    if (total && available <= total) label(ram, "Memory    %lu of %lu MiB", (total - available) / 1024, total / 1024);
    struct statvfs fs;
    if (!statvfs("/", &fs))
        label(disk, "Disk    %.1f GiB free", (double)fs.f_bavail * fs.f_frsize / (1ULL << 30));
    struct sysinfo info;
    if (!sysinfo(&info)) label(uptime, "Uptime    %ld h %02ld min", info.uptime / 3600, info.uptime / 60 % 60);
    struct ifaddrs *list;
    label(network, "Network    Offline");
    if (!getifaddrs(&list)) {
        for (struct ifaddrs *a = list; a; a = a->ifa_next) {
            if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || !strcmp(a->ifa_name, "lo")) continue;
            char address[INET_ADDRSTRLEN];
            if (inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, address, sizeof address))
                label(network, "Network    %s", address);
            break;
        }
        freeifaddrs(list);
    }
    gboolean mounted = share_mounted();
    gtk_widget_set_sensitive(shared, mounted);
    gtk_widget_set_sensitive(terminal, mounted);
    gtk_widget_set_sensitive(capture, mounted);
    gtk_widget_set_sensitive(convert_item, mounted && !converting && access("/dev/henge-video", R_OK) == 0);
    label(shared, "%s", mounted ? "Open Shared Folder" : "Shared Folder Unavailable");
}

static void update_clock(void) {
    time_t now = time(NULL);
    char text[64];
    strftime(text, sizeof text, short_clock ? "%H:%M" : "%a %d %b    %H:%M %Z", localtime(&now));
    if (strcmp(gtk_label_get_text(GTK_LABEL(clock_label)), text)) gtk_label_set_text(GTK_LABEL(clock_label), text);
}

/* Keep every action, including Shut Down, above the on-screen keyboard.
   Move the existing live readings together so they keep updating. */
static void fit_menu(gboolean compact) {
    if (gtk_widget_get_visible(info) == compact) return;
    if (gtk_widget_get_mapped(menu)) gtk_menu_popdown(GTK_MENU(menu));
    GtkWidget *details = gtk_menu_item_get_submenu(GTK_MENU_ITEM(info));
    GtkWidget *target = compact ? details : menu;
    GtkStyleContext *style = gtk_widget_get_style_context(menu);
    if (compact) gtk_style_context_add_class(style, "compact");
    else gtk_style_context_remove_class(style, "compact");

    GList *items = gtk_container_get_children(GTK_CONTAINER(menu));
    int position = compact ? 0 : g_list_index(items, info) + 1;
    g_list_free(items);
    GtkWidget *readings[] = { cpu, ram, display, graphics, disk, network, uptime,
                              host_divider, host_cpu, battery, temperature };
    for (size_t i = 0; i < G_N_ELEMENTS(readings); i++) {
        GtkWidget *w = readings[i];
        if (!w) continue;
        g_object_ref(w);
        gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(w)), w);
        gtk_menu_shell_insert(GTK_MENU_SHELL(target), w, position++);
        g_object_unref(w);
    }
    gtk_widget_set_visible(info, compact);
}

/* A layer surface can request more than the compositor offers. Use the
   monitor's logical width so Retina and standard mode have the same layout.
   The guest's app menu remains available in a narrow window. */
static void fit_panel(GdkMonitor *monitor, GParamSpec *property, gpointer unused) {
    (void)property;
    (void)unused;
    GdkRectangle area;
    gdk_monitor_get_geometry(monitor, &area);
    fit_menu(area.height < (omarchy ? 710 : 670));
    short_clock = area.width < 840;
    gtk_widget_set_visible(editor_button, area.width >= 700);
    gtk_widget_set_visible(files_button, area.width >= 630);
    gtk_widget_set_visible(browser_button, area.width >= 560);
    gtk_widget_set_visible(terminal_button, area.width >= 470);
    gtk_widget_set_visible(clock_label, area.width >= 390);
    gtk_widget_set_visible(cpu_button, area.width >= 340);
    update_clock();
}

static gboolean update(gpointer unused) {
    (void)unused;
    gpu_reclaim();
    static uint64_t previous, previous_idle;
    FILE *f = fopen("/proc/stat", "r");
    if (f) {
        unsigned long long user, nice, sys, idle, wait, irq, softirq, steal;
        if (fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &user, &nice, &sys, &idle, &wait, &irq, &softirq, &steal) == 8) {
            uint64_t total = user + nice + sys + idle + wait + irq + softirq + steal;
            uint64_t rest = idle + wait;
            if (previous && total > previous && rest >= previous_idle) {
                double used = 100.0 * (1.0 - (double)(rest - previous_idle) / (total - previous));
                char text[32];
                snprintf(text, sizeof text, "CPU  %.0f%%", MAX(used, 0.0));
                if (strcmp(gtk_button_get_label(GTK_BUTTON(cpu_button)), text))
                    gtk_button_set_label(GTK_BUTTON(cpu_button), text);
                int cores = get_nprocs();
                label(cpu, "%s CPU    %.0f%%  ·  %d %s", omarchy ? "Omarchy" : "Arch",
                      MAX(used, 0.0), cores, cores == 1 ? "core" : "cores");
            }
            previous = total;
            previous_idle = rest;
        }
        fclose(f);
    }
    update_clock();
    if (gtk_widget_get_mapped(menu)) update_menu();
    return G_SOURCE_CONTINUE;
}

static void popup(GtkWidget *button, gpointer unused) {
    (void)unused;
    update_menu();
    gtk_menu_popup_at_widget(GTK_MENU(menu), button, GDK_GRAVITY_SOUTH_WEST, GDK_GRAVITY_NORTH_WEST, NULL);
}

static GtkWidget *button(GtkWidget *row, const char *text, const char *command) {
    GtkWidget *b = gtk_button_new_with_label(text);
    gtk_widget_set_can_focus(b, FALSE);
    g_signal_connect(b, "clicked", command ? G_CALLBACK(launch) : G_CALLBACK(popup), (gpointer)command);
    gtk_box_pack_start(GTK_BOX(row), b, FALSE, FALSE, 0);
    return b;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--gpu-probe")) return gpu_open() ? 0 : 1;
    if (argc == 2 && !strcmp(argv[1], "--timezone")) return print_timezone();
    if (argc == 2 && (!strcmp(argv[1], "--probe") || !strcmp(argv[1], "--disconnect"))) {
        volatile uint32_t *device = hm_open(NULL);
        if (!device) return 1;
        if (!strcmp(argv[1], "--disconnect")) device[1] = 1;
        return 0;
    }
    gtk_init(&argc, &argv);
    if (!gtk_layer_is_supported()) return 1;
    /* Henge's Omarchy session also exports OMARCHY_PATH on its recovery
       desktop. Only Hyprland runs the shell that handles omarchy-menu. */
    omarchy = !g_strcmp0(g_getenv("OMARCHY_PATH"), "/usr/share/omarchy");
    gboolean hyprland = omarchy && !g_strcmp0(g_getenv("XDG_CURRENT_DESKTOP"), "Hyprland");
    GtkCssProvider *style = gtk_css_provider_new();
    gtk_css_provider_load_from_data(style, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(style),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(style);
    GtkWidget *bar = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_layer_init_for_window(GTK_WINDOW(bar));
    gtk_layer_set_namespace(GTK_WINDOW(bar), "henge");
    gtk_layer_set_layer(GTK_WINDOW(bar), GTK_LAYER_SHELL_LAYER_TOP);
    gtk_layer_set_anchor(GTK_WINDOW(bar), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(bar), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
    gtk_layer_set_anchor(GTK_WINDOW(bar), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    gtk_layer_auto_exclusive_zone_enable(GTK_WINDOW(bar));
    gtk_widget_set_name(bar, "bar");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_container_set_border_width(GTK_CONTAINER(row), 4);
    gtk_container_add(GTK_CONTAINER(bar), row);
    gtk_widget_set_name(button(row, "Henge  ▾", NULL), "brand");
    gtk_box_pack_start(GTK_BOX(row), gtk_separator_new(GTK_ORIENTATION_VERTICAL), FALSE, FALSE, 4);
    if (hyprland && !access("/usr/bin/omarchy-menu", X_OK))
        button(row, "Omarchy", "/usr/bin/omarchy-menu");
    else
        button(row, "Applications", "/usr/bin/fuzzel");
    terminal_button = button(row, "Terminal", "/usr/bin/foot");
    files_button = button(row, "Files", "/usr/bin/thunar /home/arch");
    editor_button = button(row, "Editor", "/usr/bin/mousepad");
    browser_button = button(row, "Firefox", "/usr/bin/firefox");
    gtk_box_pack_start(GTK_BOX(row), gtk_label_new(NULL), TRUE, TRUE, 0);
    cpu_button = button(row, "CPU  …", NULL);
    gtk_widget_set_name(cpu_button, "usage");
    clock_label = gtk_label_new(NULL);
    gtk_box_pack_start(GTK_BOX(row), clock_label, FALSE, FALSE, 12);
    menu = gtk_menu_new();
    gtk_widget_set_name(menu, "helper");
    gtk_menu_attach_to_widget(GTK_MENU(menu), bar, NULL);
    if (omarchy) item(hyprland ? "Omarchy  ·  Hyprland" : "Omarchy  ·  Recovery", NULL);
    else item("Arch Linux ARM  ·  Wayland", NULL);
    separator();
    shared = item("Open Shared Folder", "/usr/bin/thunar /home/arch/Shared");
    terminal = item("Terminal in Shared", "/usr/bin/foot --working-directory=/home/arch/Shared");
    capture = item("Save Screenshot to Shared", NULL);
    g_signal_connect(capture, "activate", G_CALLBACK(screenshot), NULL);
    convert_item = item("Convert Video to Shared…", NULL);
    g_signal_connect(convert_item, "activate", G_CALLBACK(convert_video), NULL);
    gboolean gpu = gpu_open();
    if (gpu && getenv("HENGE_OPENGL"))
        item("Check GPU Acceleration", "/usr/bin/foot --hold --title='Henge Graphics' /usr/local/bin/henge-gpu --check");
    controls = item("Show Henge Controls", NULL);
    gtk_widget_set_sensitive(controls, TRUE);
    g_signal_connect(controls, "activate", G_CALLBACK(toggle_controls), NULL);
    link_start();
    add_alt_super();
    separator();
    info = item("System Information", NULL);
    GtkWidget *details = gtk_menu_new();
    gtk_widget_set_name(details, "helper");
    gtk_style_context_add_class(gtk_widget_get_style_context(details), "compact");
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(info), details);
    gtk_widget_set_sensitive(info, TRUE);
    cpu = item("CPU    Measuring…", NULL);
    ram = item("Memory", NULL);
    display = item(getenv("HENGE_METAL") ? "Display    Metal" : "Display    Software", NULL);
    if (gpu) graphics = item(getenv("HENGE_OPENGL") ? "Graphics    Vulkan + OpenGL" : "Graphics    Vulkan", NULL);
    disk = item("Disk", NULL);
    network = item("Network", NULL);
    uptime = item("Uptime", NULL);
    host_divider = gtk_separator_menu_item_new();
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), host_divider);
    host_cpu = item("Henge CPU", NULL);
    battery = item("Battery", NULL);
    temperature = item("Thermal state", NULL);
    separator();
    GtkWidget *power = item(omarchy ? "Shut Down Omarchy…" : "Shut Down Arch Linux…", NULL);
    gtk_widget_set_sensitive(power, TRUE);
    g_signal_connect(power, "activate", G_CALLBACK(power_off), NULL);
    gtk_widget_show_all(menu);
    gtk_widget_hide(info);
    update(NULL);
    g_timeout_add_seconds(2, update, NULL);
    gtk_widget_show_all(bar);
    GdkMonitor *monitor = gdk_display_get_monitor(gdk_display_get_default(), 0);
    if (monitor) {
        g_signal_connect(monitor, "notify::geometry", G_CALLBACK(fit_panel), NULL);
        fit_panel(monitor, NULL, NULL);
    }
    if (link_registers && link_registers[HH_CONTROLS]) link_registers[HH_CONTROLS] = HH_PANEL_READY;
    gtk_main();
    return 0;
}
