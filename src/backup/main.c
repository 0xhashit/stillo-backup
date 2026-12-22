/* stillo-backup: the Backups app and the backup command line.
 *
 * The window has two parts, chosen at the top:
 *   Files           browse every backup of your files along a timeline, as they were then, and bring files
 *                   and folders back to where they were (or somewhere else).
 *   Restore Points  the system's restore points, made before each update, and going back to one.
 * Settings > Backup chooses the disk, the password, compression, the schedule and what is backed up.
 *
 * The command line (no window):
 *   stillo-backup --run [--scheduled]      back up now (the timer passes --scheduled: only when one is due)
 *   stillo-backup --stop                   stop a running backup
 *   stillo-backup --setup FOLDER --encrypt yes|no [--compression auto|max|off]
 *                                          use FOLDER for backups (made, or opened when it holds one); the
 *                                          password is the first line on stdin
 *   stillo-backup --page files|restore-points   open the window on that part */
#define _GNU_SOURCE
#include "engine.h"

#include <errno.h>

#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <json-glib/json-glib.h>
#include <string.h>

#ifndef STILLO_LIBEXEC
#define STILLO_LIBEXEC "/usr/lib/stillo"
#endif
#ifndef STILLO_SETTINGS_CSS
#define STILLO_SETTINGS_CSS "/usr/share/stillo/settings.css"
#endif
#ifndef STILLO_BACKUP_CSS
#define STILLO_BACKUP_CSS "/usr/share/stillo/backup.css"
#endif
#define HELPER STILLO_LIBEXEC "/stillo-backup-helper"

static GtkWidget *window, *stack;
static char *start_page, *start_at;

static GtkWidget *label(const char *text, const char *style) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_line_wrap(GTK_LABEL(l), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(l), 70);
    if (style)
        gtk_style_context_add_class(gtk_widget_get_style_context(l), style);
    return l;
}

static void add_class(GtkWidget *w, const char *c) { gtk_style_context_add_class(gtk_widget_get_style_context(w), c); }

static GtkWidget *tile(const char *icon, const char *tint, int size) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    add_class(box, "fg-icon-tile");
    if (tint) {
        g_autofree char *t = g_strdup_printf("fg-tint-%s", tint);
        add_class(box, t);
        add_class(box, "bk-tinted");
    }
    if (size > 32)
        add_class(box, "bk-large");
    GtkWidget *img = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(img), size > 32 ? 26 : 16);
    gtk_box_set_center_widget(GTK_BOX(box), img);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(box, size, size);
    return box;
}

static GtkWidget *button(const char *text, GCallback cb, gpointer data, gboolean suggested) {
    GtkWidget *b = gtk_button_new_with_label(text);
    if (suggested)
        add_class(b, "suggested-action");
    gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
    if (cb)
        g_signal_connect(b, "clicked", cb, data);
    return b;
}

static void clear(GtkWidget *container) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(container));
    for (GList *l = kids; l; l = l->next)
        gtk_widget_destroy(l->data);
    g_list_free(kids);
}

static void message(GtkMessageType type, const char *title, const char *detail) {
    GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, type,
                                          GTK_BUTTONS_CLOSE, "%s", title);
    if (detail)
        gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "%s", detail);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

static void open_settings(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {"stillo-settings", "--page", "backup", NULL};
    g_autoptr(GError) error = NULL;
    if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error))
        message(GTK_MESSAGE_ERROR, "Settings could not be opened", error->message);
}

/* ---- restic, without blocking the window ----------------------------------------------------------------------- */

typedef void (*ResticDone)(int status, const char *out, const char *err, gpointer data);
typedef struct {
    ResticDone done;
    gpointer data;
} Call;

static void restic_finished(GObject *src, GAsyncResult *res, gpointer data) {
    Call *call = data;
    g_autofree char *out = NULL, *err = NULL;
    g_autoptr(GError) error = NULL;
    GSubprocess *p = G_SUBPROCESS(src);
    int status = -1;
    if (g_subprocess_communicate_utf8_finish(p, res, &out, &err, &error))
        status = g_subprocess_get_if_exited(p) ? g_subprocess_get_exit_status(p) : -1;
    call->done(status, out ? out : "", err ? err : (error ? error->message : ""), call->data);
    g_free(call);
}

static BkConfig *config;
static char *repo, *password;

static void restic_async(GPtrArray *argv, ResticDone done, gpointer data) {
    g_ptr_array_add(argv, NULL);
    g_auto(GStrv) env = bk_restic_env(config, repo, password);
    g_autoptr(GSubprocessLauncher) l =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_set_environ(l, env);
    g_autoptr(GError) error = NULL;
    g_autoptr(GSubprocess) p = g_subprocess_launcher_spawnv(l, (const char *const *)argv->pdata, &error);
    g_ptr_array_unref(argv);
    if (!p) {
        done(-1, "", error->message, data);
        return;
    }
    Call *call = g_new0(Call, 1);
    call->done = done;
    call->data = data;
    g_subprocess_communicate_utf8_async(p, NULL, NULL, restic_finished, call);
}

static GPtrArray *restic_args(const char *command, ...) {
    GPtrArray *a = bk_restic_argv(config, command);
    va_list ap;
    va_start(ap, command);
    for (const char *s; (s = va_arg(ap, const char *));)
        g_ptr_array_add(a, g_strdup(s));
    va_end(ap);
    return a;
}

/* ================================================================================================================
 * Files
 * ================================================================================================================ */

typedef struct {
    char *id, *short_id;
    gint64 time;
    char **paths;
} Snap;

static GPtrArray *snaps; /* newest first */
static int shown = -1;   /* the backup shown */
static char *folder;     /* the folder shown in it */
static GtkWidget *files_box, *status_tile_box, *status_title, *status_detail, *status_trailing, *timeline, *pathbar, *tree,
    *restore_button, *restore_to_button, *list_stack, *list_message, *search_entry;
static GtkListStore *store;
static gboolean listing, restoring, was_running, show_hidden;
static guint poll_id;

enum { COL_ICON, COL_NAME, COL_DATE, COL_SIZE, COL_NOTE, COL_PATH, COL_DIR, COL_SORT_TIME, COL_SORT_SIZE, N_COLS };

static void snap_free(gpointer p) {
    Snap *s = p;
    g_free(s->id), g_free(s->short_id), g_strfreev(s->paths);
    g_free(s);
}

static void load_snapshots(void);
static void show_folder(const char *path);
static void refresh_status(void);

/* The common folder of the backup's paths: where browsing starts. */
static char *start_folder(Snap *s) {
    const char *home = g_get_home_dir();
    for (int i = 0; s->paths && s->paths[i]; i++)
        if (g_str_equal(s->paths[i], home))
            return g_strdup(home);
    if (s->paths && s->paths[0] && !s->paths[1])
        return g_strdup(s->paths[0]);
    return g_strdup("/");
}

static void set_list_message(const char *icon, const char *title, const char *detail, GtkWidget *action) {
    clear(list_message);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    if (icon) {
        GtkWidget *t = tile(icon, "blue", 56);
        gtk_widget_set_halign(t, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(box), t, FALSE, FALSE, 4);
    }
    GtkWidget *l = label(title, "bk-empty-title");
    gtk_label_set_xalign(GTK_LABEL(l), 0.5);
    gtk_label_set_justify(GTK_LABEL(l), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(box), l, FALSE, FALSE, 0);
    if (detail) {
        GtkWidget *d = label(detail, "fg-detail");
        gtk_label_set_xalign(GTK_LABEL(d), 0.5);
        gtk_label_set_justify(GTK_LABEL(d), GTK_JUSTIFY_CENTER);
        gtk_label_set_max_width_chars(GTK_LABEL(d), 52);
        gtk_box_pack_start(GTK_BOX(box), d, FALSE, FALSE, 0);
    }
    if (action) {
        gtk_widget_set_halign(action, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(box), action, FALSE, FALSE, 8);
    }
    gtk_container_add(GTK_CONTAINER(list_message), box);
    gtk_widget_show_all(list_message);
    gtk_stack_set_visible_child_name(GTK_STACK(list_stack), "message");
}

/* ---- the status strip ---------------------------------------------------------------------------------------- */

static void back_up_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {"systemctl", "--user", "start", "--no-block", "stillo-backup-now.service", NULL};
    int status = 1;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL,
                 NULL, NULL, NULL, &status, NULL);
    if (!g_spawn_check_wait_status(status, NULL)) {
        /* No user service manager (a lab, a container): run it directly. */
        g_autofree char *self = g_file_read_link("/proc/self/exe", NULL);
        const char *run[] = {self ? self : "stillo-backup", "--run", NULL};
        g_spawn_async(NULL, (char **)run, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
    }
    g_timeout_add(400, (GSourceFunc)(void (*)(void))refresh_status, NULL);
}

static void stop_backup(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    bk_cli_stop();
}

static gboolean pid_alive(gint64 pid) {
    if (pid <= 1)
        return FALSE;
    g_autofree char *proc = g_strdup_printf("/proc/%" G_GINT64_FORMAT, pid);
    return g_file_test(proc, G_FILE_TEST_EXISTS);
}

static void refresh_status(void) {
    if (!status_title)
        return;
    g_autoptr(GKeyFile) s = bk_state_load();
    gboolean running = g_key_file_get_boolean(s, "status", "running", NULL) &&
                       pid_alive(g_key_file_get_int64(s, "status", "pid", NULL));
    gint64 last = g_key_file_get_int64(s, "status", "last-success", NULL);
    g_autofree char *error = g_key_file_get_string(s, "status", "last-error", NULL);
    g_autofree char *warning = g_key_file_get_string(s, "status", "last-warning", NULL);
    int count = g_key_file_get_integer(s, "status", "backups", NULL);
    guint64 free_bytes = g_key_file_get_uint64(s, "status", "disk-free", NULL);

    clear(status_tile_box);
    clear(status_trailing);
    const char *disk = config->label ? config->label : "the backup disk";
    if (running) {
        double f = g_key_file_get_double(s, "status", "fraction", NULL);
        g_autofree char *phase = g_key_file_get_string(s, "status", "phase", NULL);
        gint64 done = g_key_file_get_int64(s, "status", "bytes-done", NULL);
        gint64 total = g_key_file_get_int64(s, "status", "bytes-total", NULL);
        gint64 left = g_key_file_get_int64(s, "status", "seconds-left", NULL);
        g_autofree char *title = g_str_equal(phase ? phase : "", "thinning") ? g_strdup("Tidying up older backups")
                                 : g_str_equal(phase ? phase : "", "copying")
                                     ? g_strdup_printf("Backing up — %d %%", (int)(f * 100 + 0.5))
                                     : g_strdup("Preparing the backup");
        gtk_label_set_text(GTK_LABEL(status_title), title);
        g_autofree char *a = bk_format_size(done), *bt = bk_format_size(total);
        g_autofree char *eta = left > 90 ? g_strdup_printf(", about %d minutes left", (int)(left / 60 + 1))
                               : left > 0 ? g_strdup(", less than 2 minutes left")
                                          : g_strdup("");
        g_autofree char *detail = total ? g_strdup_printf("%s of %s to %s%s", a, bt, disk, eta)
                                        : g_strdup_printf("Looking for changes since the last backup to %s", disk);
        gtk_label_set_text(GTK_LABEL(status_detail), detail);
        gtk_box_pack_start(GTK_BOX(status_tile_box), tile("emblem-synchronizing-symbolic", "blue", 40), FALSE, FALSE, 0);
        GtkWidget *bar = gtk_progress_bar_new();
        add_class(bar, "bk-bar");
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), f);
        gtk_widget_set_size_request(bar, 160, -1);
        gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(status_trailing), bar, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(status_trailing), button("Stop", G_CALLBACK(stop_backup), NULL, FALSE), FALSE, FALSE, 0);
    } else {
        g_autofree char *when = bk_format_when(last);
        g_autofree char *title = last ? g_strdup_printf("Last backup %s", when) : g_strdup("No backup yet");
        gtk_label_set_text(GTK_LABEL(status_title), title);
        GString *d = g_string_new(NULL);
        if (error) {
            g_string_append(d, error);
        } else {
            g_string_append_printf(d, "On %s", disk);
            g_string_append(d, config->encrypt ? " · Encrypted" : " · Not encrypted");
            if (count)
                g_string_append_printf(d, count == 1 ? " · %d backup" : " · %d backups", count);
            if (free_bytes) {
                g_autofree char *fb = bk_format_size(free_bytes);
                g_string_append_printf(d, " · %s free", fb);
            }
            if (warning)
                g_string_append_printf(d, "\n%s", warning);
        }
        gtk_label_set_text(GTK_LABEL(status_detail), d->str);
        g_string_free(d, TRUE);
        gtk_box_pack_start(GTK_BOX(status_tile_box),
                           tile(error ? "dialog-warning-symbolic" : "drive-harddisk-symbolic", error ? "orange" : "blue", 40),
                           FALSE, FALSE, 0);
        GtkWidget *now = button("Back Up Now", G_CALLBACK(back_up_now), NULL, TRUE);
        gtk_widget_set_sensitive(now, repo != NULL);
        gtk_box_pack_start(GTK_BOX(status_trailing), now, FALSE, FALSE, 0);
    }
    gtk_widget_show_all(status_tile_box);
    gtk_widget_show_all(status_trailing);
    if (was_running && !running && repo)
        load_snapshots();
    was_running = running;
}

static gboolean poll_status(gpointer d) {
    (void)d;
    refresh_status();
    return G_SOURCE_CONTINUE;
}

/* ---- the timeline ---------------------------------------------------------------------------------------------- */

static char *day_title(gint64 t) {
    g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(t);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    int y = g_date_time_get_year(then);
    int dt = g_date_time_get_day_of_year(then), dn = g_date_time_get_day_of_year(now);
    if (y == g_date_time_get_year(now) && dt == dn)
        return g_strdup("Today");
    if (y == g_date_time_get_year(now) && dt == dn - 1)
        return g_strdup("Yesterday");
    if (y == g_date_time_get_year(now))
        return g_date_time_format(then, "%A %-d %B");
    return g_date_time_format(then, "%-d %B %Y");
}

static void timeline_selected(GtkListBox *box, GtkListBoxRow *row, gpointer d) {
    (void)box, (void)d;
    if (!row)
        return;
    int i = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "snap")) - 1;
    if (i < 0 || i == shown)
        return;
    shown = i;
    show_folder(folder);
}

static void fill_timeline(void) {
    clear(timeline);
    char *last_day = NULL;
    GtkListBoxRow *select = NULL;
    for (guint i = 0; i < snaps->len; i++) {
        Snap *s = snaps->pdata[i];
        g_autofree char *day = day_title(s->time);
        if (!last_day || !g_str_equal(last_day, day)) {
            GtkWidget *head = gtk_list_box_row_new();
            gtk_list_box_row_set_selectable(GTK_LIST_BOX_ROW(head), FALSE);
            gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(head), FALSE);
            add_class(head, "bk-day");
            gtk_container_add(GTK_CONTAINER(head), label(day, "bk-day-title"));
            gtk_container_add(GTK_CONTAINER(timeline), head);
            g_free(last_day);
            last_day = g_strdup(day);
        }
        GtkWidget *row = gtk_list_box_row_new();
        add_class(row, "bk-tick");
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        add_class(dot, "bk-dot");
        gtk_widget_set_valign(dot, GTK_ALIGN_CENTER);
        gtk_widget_set_size_request(dot, 9, 9);
        g_autoptr(GDateTime) d = g_date_time_new_from_unix_local(s->time);
        g_autofree char *clock = g_date_time_format(d, "%H:%M");
        gtk_box_pack_start(GTK_BOX(line), dot, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(line), label(clock, "bk-time"), TRUE, TRUE, 0);
        if (i == 0)
            gtk_box_pack_end(GTK_BOX(line), label("Latest", "bk-latest"), FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(row), line);
        g_object_set_data(G_OBJECT(row), "snap", GINT_TO_POINTER(i + 1));
        g_autofree char *tip = g_date_time_format(d, "%A %-d %B %Y, %H:%M");
        gtk_widget_set_tooltip_text(row, tip);
        gtk_container_add(GTK_CONTAINER(timeline), row);
        if ((int)i == shown)
            select = GTK_LIST_BOX_ROW(row);
    }
    g_free(last_day);
    gtk_widget_show_all(timeline);
    if (select)
        gtk_list_box_select_row(GTK_LIST_BOX(timeline), select);
}

/* ---- the folder list ----------------------------------------------------------------------------------------- */

static void path_clicked(GtkButton *b, gpointer d) {
    (void)d;
    const char *path = g_object_get_data(G_OBJECT(b), "path");
    show_folder(path);
}

static void fill_pathbar(void) {
    clear(pathbar);
    const char *home = g_get_home_dir();
    GPtrArray *parts = g_ptr_array_new_with_free_func(g_free);
    gboolean in_home = g_str_equal(folder, home) || (g_str_has_prefix(folder, home) && folder[strlen(home)] == '/');
    for (char *p = g_strdup(folder); p;) {
        g_ptr_array_insert(parts, 0, p);
        if (g_str_equal(p, "/") || (in_home && g_str_equal(p, home)))
            break;
        char *parent = g_path_get_dirname(p);
        p = parent;
    }
    for (guint i = 0; i < parts->len; i++) {
        const char *p = parts->pdata[i];
        g_autofree char *base = g_path_get_basename(p);
        const char *name = g_str_equal(p, "/") ? "Computer" : g_str_equal(p, home) ? "Home" : base;
        GtkWidget *b = gtk_button_new_with_label(name);
        add_class(b, "bk-crumb");
        if (i + 1 == parts->len)
            add_class(b, "bk-crumb-current");
        g_object_set_data_full(G_OBJECT(b), "path", g_strdup(p), g_free);
        g_signal_connect(b, "clicked", G_CALLBACK(path_clicked), NULL);
        gtk_box_pack_start(GTK_BOX(pathbar), b, FALSE, FALSE, 0);
        if (i + 1 < parts->len) {
            GtkWidget *sep = gtk_image_new_from_icon_name("go-next-symbolic", GTK_ICON_SIZE_MENU);
            add_class(sep, "bk-crumb-sep");
            gtk_box_pack_start(GTK_BOX(pathbar), sep, FALSE, FALSE, 0);
        }
    }
    g_ptr_array_unref(parts);
    gtk_widget_show_all(pathbar);
}

static GIcon *icon_for(const char *name, gboolean dir) {
    if (dir)
        return g_themed_icon_new("folder");
    g_autofree char *type = g_content_type_guess(name, NULL, 0, NULL);
    return g_content_type_get_icon(type);
}

typedef struct {
    char *folder;
    int snap;
} Listing;

static void listed(int status, const char *out, const char *err, gpointer data) {
    Listing *l = data;
    listing = FALSE;
    if (!tree || l->snap != shown || g_strcmp0(l->folder, folder) != 0) {
        g_free(l->folder), g_free(l);
        return;
    }
    gtk_list_store_clear(store);
    if (status != 0) {
        set_list_message("dialog-warning-symbolic", "This folder could not be read from the backup", err, NULL);
        g_free(l->folder), g_free(l);
        return;
    }
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    int n = 0;
    for (int i = 0; lines[i]; i++) {
        if (!*lines[i])
            continue;
        g_autoptr(JsonParser) p = json_parser_new();
        if (!json_parser_load_from_data(p, lines[i], -1, NULL) || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p)))
            continue;
        JsonObject *o = json_node_get_object(json_parser_get_root(p));
        const char *kind = json_object_get_string_member_with_default(o, "struct_type", "");
        const char *path = json_object_get_string_member_with_default(o, "path", "");
        if (!g_str_equal(kind, "node") || g_str_equal(path, folder))
            continue;
        g_autofree char *parent = g_path_get_dirname(path);
        if (!g_str_equal(parent, folder))
            continue;
        const char *name = json_object_get_string_member_with_default(o, "name", "");
        if (name[0] == '.' && !show_hidden)
            continue;
        const char *type = json_object_get_string_member_with_default(o, "type", "file");
        gboolean dir = g_str_equal(type, "dir");
        gint64 size = json_object_get_int_member_with_default(o, "size", 0);
        const char *mtime = json_object_get_string_member_with_default(o, "mtime", "");
        g_autoptr(GDateTime) mt = g_date_time_new_from_iso8601(mtime, NULL);
        gint64 t = mt ? g_date_time_to_unix(mt) : 0;
        g_autofree char *date = t ? bk_format_when(t) : g_strdup("");
        if (date[0])
            date[0] = g_ascii_toupper(date[0]);
        g_autofree char *sz = dir ? g_strdup("—") : bk_format_size(size);
        /* How the backup's copy compares with the one on this computer. */
        const char *note = "";
        GStatBuf st;
        if (g_lstat(path, &st) != 0)
            note = "Not on this computer";
        else if (!dir && (st.st_mtime != t || (gint64)st.st_size != size))
            note = "Changed since";
        g_autoptr(GIcon) icon = icon_for(name, dir);
        GtkTreeIter it;
        gtk_list_store_insert_with_values(store, &it, -1, COL_ICON, icon, COL_NAME, name, COL_DATE, date, COL_SIZE, sz,
                                          COL_NOTE, note, COL_PATH, path, COL_DIR, dir, COL_SORT_TIME, t, COL_SORT_SIZE,
                                          dir ? -1 : size, -1);
        n++;
    }
    if (n == 0)
        set_list_message(NULL, "This folder was empty", NULL, NULL);
    else
        gtk_stack_set_visible_child_name(GTK_STACK(list_stack), "list");
    g_free(l->folder), g_free(l);
}

static void show_folder(const char *path) {
    if (shown < 0 || shown >= (int)snaps->len)
        return;
    if (path != folder) {
        g_free(folder);
        folder = g_strdup(path);
    }
    fill_pathbar();
    Snap *s = snaps->pdata[shown];
    listing = TRUE;
    gtk_list_store_clear(store);
    set_list_message(NULL, "Reading the backup…", NULL, gtk_spinner_new());
    GList *kids = gtk_container_get_children(GTK_CONTAINER(list_message));
    if (kids) {
        GList *inner = gtk_container_get_children(GTK_CONTAINER(kids->data));
        for (GList *k = inner; k; k = k->next)
            if (GTK_IS_SPINNER(k->data))
                gtk_spinner_start(k->data);
        g_list_free(inner);
    }
    g_list_free(kids);
    Listing *l = g_new0(Listing, 1);
    l->folder = g_strdup(folder);
    l->snap = shown;
    restic_async(restic_args("ls", "--json", "--no-lock", s->id, folder, NULL), listed, l);
    gtk_widget_set_sensitive(restore_button, FALSE);
    gtk_widget_set_sensitive(restore_to_button, FALSE);
}

static gboolean key_pressed(GtkWidget *w, GdkEventKey *e, gpointer d) {
    (void)w, (void)d;
    if ((e->state & GDK_CONTROL_MASK) && (e->keyval == GDK_KEY_h || e->keyval == GDK_KEY_H) && folder && tree) {
        show_hidden = !show_hidden;
        show_folder(folder);
        return TRUE;
    }
    if ((e->state & GDK_MOD1_MASK) && e->keyval == GDK_KEY_Up && folder && !g_str_equal(folder, "/") && tree) {
        g_autofree char *up = g_path_get_dirname(folder);
        show_folder(up);
        return TRUE;
    }
    return FALSE;
}

static void row_activated(GtkTreeView *view, GtkTreePath *tp, GtkTreeViewColumn *col, gpointer d) {
    (void)col, (void)d;
    GtkTreeModel *m = gtk_tree_view_get_model(view);
    GtkTreeIter it;
    if (!gtk_tree_model_get_iter(m, &it, tp))
        return;
    gboolean dir;
    g_autofree char *path = NULL;
    gtk_tree_model_get(m, &it, COL_DIR, &dir, COL_PATH, &path, -1);
    if (dir)
        show_folder(path);
}

static void selection_changed(GtkTreeSelection *sel, gpointer d) {
    (void)d;
    gboolean any = gtk_tree_selection_count_selected_rows(sel) > 0 && !restoring;
    gtk_widget_set_sensitive(restore_button, any);
    gtk_widget_set_sensitive(restore_to_button, any);
}

/* ---- restoring ----------------------------------------------------------------------------------------------- */

typedef struct {
    GPtrArray *paths; /* what to bring back */
    char *target;     /* NULL: where each was */
    char *tmp;        /* restic restores into this folder first */
    gboolean keep_both;
    char *snap_id;
    gint64 snap_time;
} Restore;

static void restore_free(Restore *r) {
    g_ptr_array_unref(r->paths);
    g_free(r->target), g_free(r->tmp), g_free(r->snap_id);
    g_free(r);
}

static gboolean remove_tree(const char *path) {
    const char *argv[] = {"rm", "-rf", "--one-file-system", "--", path, NULL};
    int status = 1;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, &status, NULL);
    return g_spawn_check_wait_status(status, NULL);
}

/* "name (12 Dec 14.02)" beside the original, or a number when that exists too. */
static char *kept_name(const char *dest, gint64 when) {
    g_autofree char *dir = g_path_get_dirname(dest), *base = g_path_get_basename(dest);
    g_autoptr(GDateTime) d = g_date_time_new_from_unix_local(when);
    g_autofree char *stamp = g_date_time_format(d, "%-d %b %H.%M");
    const char *dot = strrchr(base, '.');
    g_autofree char *stem = dot && dot != base ? g_strndup(base, dot - base) : g_strdup(base);
    const char *ext = dot && dot != base ? dot : "";
    for (int n = 1; n < 100; n++) {
        g_autofree char *name = n == 1 ? g_strdup_printf("%s (%s)%s", stem, stamp, ext)
                                       : g_strdup_printf("%s (%s, %d)%s", stem, stamp, n, ext);
        char *full = g_build_filename(dir, name, NULL);
        if (!g_file_test(full, G_FILE_TEST_EXISTS))
            return full;
        g_free(full);
    }
    return g_build_filename(dir, base, NULL);
}

static void restore_finished(int status, const char *out, const char *err, gpointer data) {
    (void)out;
    Restore *r = data;
    restoring = FALSE;
    int moved = 0;
    GString *problems = g_string_new(NULL);
    if (status == 0) {
        for (guint i = 0; i < r->paths->len; i++) {
            const char *path = r->paths->pdata[i];
            g_autofree char *from = g_build_filename(r->tmp, path, NULL);
            g_autofree char *base = g_path_get_basename(path);
            g_autofree char *dest = r->target ? g_build_filename(r->target, base, NULL) : g_strdup(path);
            if (g_file_test(dest, G_FILE_TEST_EXISTS) || g_file_test(dest, G_FILE_TEST_IS_SYMLINK)) {
                if (r->keep_both) {
                    g_free(dest);
                    dest = kept_name(r->target ? g_build_filename(r->target, base, NULL) : path, r->snap_time);
                } else {
                    /* Replace: the current one goes to the Trash, so nothing is lost by a wrong click. */
                    g_autoptr(GFile) f = g_file_new_for_path(dest);
                    if (!g_file_trash(f, NULL, NULL) && !remove_tree(dest)) {
                        g_string_append_printf(problems, "%s could not be replaced.\n", base);
                        continue;
                    }
                }
            }
            if (g_rename(from, dest) == 0)
                moved++;
            else
                g_string_append_printf(problems, "%s: %s\n", base, g_strerror(errno));
        }
    } else {
        g_string_append(problems, err && *err ? err : "restic could not restore the files.");
    }
    remove_tree(r->tmp);
    refresh_status();
    if (problems->len)
        message(GTK_MESSAGE_ERROR, moved ? "Some items could not be restored" : "Nothing was restored", problems->str);
    else
        show_folder(folder);
    g_string_free(problems, TRUE);
    restore_free(r);
}

static void start_restore(GPtrArray *paths, const char *target) {
    Snap *s = snaps->pdata[shown];
    Restore *r = g_new0(Restore, 1);
    r->paths = paths;
    r->target = g_strdup(target);
    r->snap_id = g_strdup(s->id);
    r->snap_time = s->time;
    /* Anything there already? Ask once for all. */
    int existing = 0;
    for (guint i = 0; i < paths->len; i++) {
        g_autofree char *base = g_path_get_basename(paths->pdata[i]);
        g_autofree char *dest = target ? g_build_filename(target, base, NULL) : g_strdup(paths->pdata[i]);
        if (g_file_test(dest, G_FILE_TEST_EXISTS))
            existing++;
    }
    if (existing) {
        GtkWidget *d = gtk_message_dialog_new(
            GTK_WINDOW(window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
            existing == 1 && paths->len == 1 ? "“%s” is already there" : "Some of these items are already there",
            existing == 1 && paths->len == 1 ? g_path_get_basename(paths->pdata[0]) : "");
        gtk_message_dialog_format_secondary_text(
            GTK_MESSAGE_DIALOG(d), "Keep Both puts the backup's copy beside the current one, with the backup's date in its "
                                   "name. Replace moves the current one to the Trash.");
        gtk_dialog_add_buttons(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL, "Replace", 1, "Keep Both", 2, NULL);
        gtk_dialog_set_default_response(GTK_DIALOG(d), 2);
        GtkWidget *keep = gtk_dialog_get_widget_for_response(GTK_DIALOG(d), 2);
        add_class(keep, "suggested-action");
        int answer = gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
        if (answer != 1 && answer != 2) {
            restore_free(r);
            return;
        }
        r->keep_both = answer == 2;
    }
    /* restic restores into a hidden folder on the same disk, then each item is moved into place. */
    g_autofree char *first = g_strdup(paths->pdata[0]);
    g_autofree char *parent = target ? g_strdup(target) : g_path_get_dirname(first);
    g_mkdir_with_parents(parent, 0755);
    g_autofree char *tmpl = g_build_filename(parent, ".stillo-restore-XXXXXX", NULL);
    if (!g_mkdtemp(tmpl)) {
        message(GTK_MESSAGE_ERROR, "Nothing was restored", "The folder cannot be written to.");
        restore_free(r);
        return;
    }
    r->tmp = g_strdup(tmpl);
    GPtrArray *a = restic_args("restore", s->id, "--target", r->tmp, NULL);
    for (guint i = 0; i < paths->len; i++) {
        g_ptr_array_add(a, g_strdup("--include"));
        g_ptr_array_add(a, g_strdup(paths->pdata[i]));
    }
    restoring = TRUE;
    gtk_widget_set_sensitive(restore_button, FALSE);
    gtk_widget_set_sensitive(restore_to_button, FALSE);
    g_autofree char *what = paths->len == 1 ? g_strdup_printf("Restoring “%s”…", g_path_get_basename(first))
                                            : g_strdup_printf("Restoring %u items…", paths->len);
    gtk_label_set_text(GTK_LABEL(status_title), what);
    restic_async(a, restore_finished, r);
}

static GPtrArray *selected_paths(void) {
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(tree));
    GtkTreeModel *m;
    GList *rows = gtk_tree_selection_get_selected_rows(sel, &m);
    for (GList *l = rows; l; l = l->next) {
        GtkTreeIter it;
        if (gtk_tree_model_get_iter(m, &it, l->data)) {
            char *path;
            gtk_tree_model_get(m, &it, COL_PATH, &path, -1);
            g_ptr_array_add(paths, path);
        }
    }
    g_list_free_full(rows, (GDestroyNotify)gtk_tree_path_free);
    return paths;
}

static void restore_clicked(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    GPtrArray *paths = selected_paths();
    if (paths->len)
        start_restore(paths, NULL);
    else
        g_ptr_array_unref(paths);
}

static void restore_to_clicked(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    GtkFileChooserNative *c = gtk_file_chooser_native_new("Restore To", GTK_WINDOW(window),
                                                          GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, "Restore Here", "Cancel");
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(c), g_get_home_dir());
    if (gtk_native_dialog_run(GTK_NATIVE_DIALOG(c)) == GTK_RESPONSE_ACCEPT) {
        g_autofree char *target = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(c));
        GPtrArray *paths = selected_paths();
        if (paths->len && target)
            start_restore(paths, target);
        else
            g_ptr_array_unref(paths);
    }
    g_object_unref(c);
}

/* ---- the backups ------------------------------------------------------------------------------------------- */

static void snapshots_loaded(int status, const char *out, const char *err, gpointer data) {
    (void)data;
    if (!timeline)
        return;
    if (status != 0) {
        g_autofree char *why = status == 12 ? g_strdup("The saved password does not open this backup.") : g_strdup(err);
        set_list_message("dialog-warning-symbolic", "The backups could not be read", why,
                         button("Open Settings", G_CALLBACK(open_settings), NULL, FALSE));
        return;
    }
    g_autoptr(JsonParser) p = json_parser_new();
    g_ptr_array_set_size(snaps, 0);
    if (json_parser_load_from_data(p, out, -1, NULL) && JSON_NODE_HOLDS_ARRAY(json_parser_get_root(p))) {
        JsonArray *a = json_node_get_array(json_parser_get_root(p));
        for (int i = (int)json_array_get_length(a) - 1; i >= 0; i--) {
            JsonObject *o = json_array_get_object_element(a, i);
            Snap *s = g_new0(Snap, 1);
            s->id = g_strdup(json_object_get_string_member_with_default(o, "id", ""));
            s->short_id = g_strdup(json_object_get_string_member_with_default(o, "short_id", ""));
            g_autoptr(GDateTime) d = g_date_time_new_from_iso8601(json_object_get_string_member_with_default(o, "time", ""), NULL);
            s->time = d ? g_date_time_to_unix(d) : 0;
            JsonArray *paths = json_object_has_member(o, "paths") ? json_object_get_array_member(o, "paths") : NULL;
            s->paths = g_new0(char *, (paths ? json_array_get_length(paths) : 0) + 1);
            for (guint j = 0; paths && j < json_array_get_length(paths); j++)
                s->paths[j] = g_strdup(json_array_get_string_element(paths, j));
            g_ptr_array_add(snaps, s);
        }
    }
    if (!snaps->len) {
        clear(timeline);
        set_list_message("drive-harddisk-symbolic", "No backups yet",
                         "The first backup copies all your files, so it takes longest. Later ones copy only what changed.",
                         button("Back Up Now", G_CALLBACK(back_up_now), NULL, TRUE));
        return;
    }
    if (shown < 0 || shown >= (int)snaps->len)
        shown = 0;
    fill_timeline();
    if (!folder)
        folder = start_at ? g_canonicalize_filename(start_at, NULL) : start_folder(snaps->pdata[shown]);
    show_folder(folder);
}

static void load_snapshots(void) {
    if (!repo)
        return;
    g_autofree char *host = g_strdup_printf("--host=%s", g_get_host_name());
    restic_async(restic_args("snapshots", "--json", "--no-lock", "--tag=stillo", host, NULL), snapshots_loaded, NULL);
}

static GtkWidget *strip_card(void) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    add_class(card, "fg-card");
    add_class(card, "bk-status");
    status_tile_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(card), status_tile_box, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    status_title = label("", "bk-status-title");
    status_detail = label("", "fg-detail");
    gtk_box_pack_start(GTK_BOX(text), status_title, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(text), status_detail, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), text, TRUE, TRUE, 0);
    status_trailing = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_end(GTK_BOX(card), status_trailing, FALSE, FALSE, 0);
    return card;
}

static gboolean search_filter(GtkTreeModel *m, int col, const char *key, GtkTreeIter *it, gpointer d) {
    (void)col, (void)d;
    g_autofree char *name = NULL;
    gtk_tree_model_get(m, it, COL_NAME, &name, -1);
    g_autofree char *a = g_utf8_casefold(name ? name : "", -1), *b = g_utf8_casefold(key, -1);
    return strstr(a, b) == NULL; /* FALSE = match */
}

static GtkWidget *files_view(void) {
    files_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    add_class(files_box, "bk-page");
    status_title = NULL;
    if (!bk_config_ready(config)) {
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
        gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
        gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
        gtk_widget_set_vexpand(box, TRUE);
        GtkWidget *t = tile("drive-harddisk-symbolic", "blue", 64);
        gtk_widget_set_halign(t, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(box), t, FALSE, FALSE, 0);
        GtkWidget *h = label("Back up your files automatically", "bk-hero-title");
        gtk_label_set_xalign(GTK_LABEL(h), 0.5);
        gtk_box_pack_start(GTK_BOX(box), h, FALSE, FALSE, 0);
        GtkWidget *d = label("Choose a disk, and Stillo keeps hourly backups for the past day, daily backups for the past "
                             "month and weekly backups for the past year, encrypted and compressed. Then come back here to "
                             "bring back any file as it was.",
                             "fg-detail");
        gtk_label_set_xalign(GTK_LABEL(d), 0.5);
        gtk_label_set_justify(GTK_LABEL(d), GTK_JUSTIFY_CENTER);
        gtk_label_set_max_width_chars(GTK_LABEL(d), 56);
        gtk_box_pack_start(GTK_BOX(box), d, FALSE, FALSE, 0);
        GtkWidget *b = button("Choose Backup Disk…", G_CALLBACK(open_settings), NULL, TRUE);
        gtk_widget_set_halign(b, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 10);
        gtk_box_pack_start(GTK_BOX(files_box), box, TRUE, TRUE, 0);
        return files_box;
    }
    gtk_box_pack_start(GTK_BOX(files_box), strip_card(), FALSE, FALSE, 0);

    GtkWidget *main = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    /* Left: the folder as it was. */
    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    add_class(left, "fg-card");
    add_class(left, "bk-browser");
    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    add_class(tools, "bk-tools");
    pathbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    GtkWidget *path_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(path_scroll), GTK_POLICY_EXTERNAL, GTK_POLICY_NEVER);
    gtk_container_add(GTK_CONTAINER(path_scroll), pathbar);
    gtk_box_pack_start(GTK_BOX(tools), path_scroll, TRUE, TRUE, 0);
    search_entry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search_entry), "Find in this folder");
    gtk_widget_set_size_request(search_entry, 200, -1);
    gtk_box_pack_end(GTK_BOX(tools), search_entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), tools, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(left), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);

    store = gtk_list_store_new(N_COLS, G_TYPE_ICON, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING,
                               G_TYPE_BOOLEAN, G_TYPE_INT64, G_TYPE_INT64);
    tree = gtk_tree_view_new_with_model(GTK_TREE_MODEL(store));
    add_class(tree, "bk-list");
    gtk_tree_view_set_search_entry(GTK_TREE_VIEW(tree), GTK_ENTRY(search_entry));
    gtk_tree_view_set_search_equal_func(GTK_TREE_VIEW(tree), search_filter, NULL, NULL);
    GtkTreeViewColumn *c = gtk_tree_view_column_new();
    gtk_tree_view_column_set_title(c, "Name");
    GtkCellRenderer *ir = gtk_cell_renderer_pixbuf_new();
    g_object_set(ir, "stock-size", GTK_ICON_SIZE_LARGE_TOOLBAR, "xpad", 4, NULL);
    gtk_tree_view_column_pack_start(c, ir, FALSE);
    gtk_tree_view_column_add_attribute(c, ir, "gicon", COL_ICON);
    GtkCellRenderer *tr = gtk_cell_renderer_text_new();
    g_object_set(tr, "ellipsize", PANGO_ELLIPSIZE_MIDDLE, "ypad", 5, NULL);
    gtk_tree_view_column_pack_start(c, tr, TRUE);
    gtk_tree_view_column_add_attribute(c, tr, "text", COL_NAME);
    gtk_tree_view_column_set_expand(c, TRUE);
    gtk_tree_view_column_set_sort_column_id(c, COL_NAME);
    gtk_tree_view_append_column(GTK_TREE_VIEW(tree), c);
    const struct {
        const char *title;
        int col, sort;
        float x;
    } cols[] = {{"Modified", COL_DATE, COL_SORT_TIME, 0}, {"Size", COL_SIZE, COL_SORT_SIZE, 1}, {"", COL_NOTE, COL_NOTE, 0}};
    for (unsigned i = 0; i < G_N_ELEMENTS(cols); i++) {
        GtkCellRenderer *r = gtk_cell_renderer_text_new();
        g_object_set(r, "xalign", cols[i].x, "xpad", 10, NULL);
        if (cols[i].col == COL_NOTE) {
            GdkRGBA accent = {0.04, 0.52, 1.0, 1.0};
            gtk_style_context_lookup_color(gtk_widget_get_style_context(tree), "theme_selected_bg_color",
                                           &accent);
            g_object_set(r, "foreground-rgba", &accent, "scale", 0.9, NULL);
        } else
            g_object_set(r, "foreground-rgba", &(GdkRGBA){0.5, 0.5, 0.5, 1.0}, NULL);
        GtkTreeViewColumn *col = gtk_tree_view_column_new_with_attributes(cols[i].title, r, "text", cols[i].col, NULL);
        gtk_tree_view_column_set_sort_column_id(col, cols[i].sort);
        gtk_tree_view_append_column(GTK_TREE_VIEW(tree), col);
    }
    gtk_tree_sortable_set_sort_column_id(GTK_TREE_SORTABLE(store), COL_NAME, GTK_SORT_ASCENDING);
    GtkTreeSelection *sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(tree));
    gtk_tree_selection_set_mode(sel, GTK_SELECTION_MULTIPLE);
    g_signal_connect(sel, "changed", G_CALLBACK(selection_changed), NULL);
    g_signal_connect(tree, "row-activated", G_CALLBACK(row_activated), NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(scroll), tree);
    list_stack = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(list_stack), scroll, "list");
    list_message = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_stack_add_named(GTK_STACK(list_stack), list_message, "message");
    gtk_box_pack_start(GTK_BOX(left), list_stack, TRUE, TRUE, 0);

    gtk_box_pack_start(GTK_BOX(left), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    add_class(actions, "bk-actions");
    GtkWidget *hint = label("Double-click a folder to open it. Ctrl+H shows hidden files.",
                            "bk-hint");
    gtk_label_set_ellipsize(GTK_LABEL(hint), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(actions), hint, TRUE, TRUE, 0);
    restore_to_button = button("Restore To…", G_CALLBACK(restore_to_clicked), NULL, FALSE);
    restore_button = button("Restore", G_CALLBACK(restore_clicked), NULL, TRUE);
    gtk_box_pack_end(GTK_BOX(actions), restore_button, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(actions), restore_to_button, FALSE, FALSE, 0);
    gtk_widget_set_sensitive(restore_button, FALSE);
    gtk_widget_set_sensitive(restore_to_button, FALSE);
    gtk_box_pack_start(GTK_BOX(left), actions, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(main), left, TRUE, TRUE, 0);

    /* Right: the timeline. */
    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    add_class(right, "fg-card");
    add_class(right, "bk-timeline-card");
    gtk_widget_set_size_request(right, 210, -1);
    GtkWidget *head = label("Backups", "bk-timeline-head");
    gtk_box_pack_start(GTK_BOX(right), head, FALSE, FALSE, 0);
    timeline = gtk_list_box_new();
    add_class(timeline, "bk-timeline");
    g_signal_connect(timeline, "row-selected", G_CALLBACK(timeline_selected), NULL);
    GtkWidget *tscroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(tscroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(tscroll), timeline);
    gtk_box_pack_start(GTK_BOX(right), tscroll, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(main), right, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(files_box), main, TRUE, TRUE, 0);

    gtk_widget_show_all(files_box);
    refresh_status();
    if (!repo) {
        g_autofree char *t = g_strdup_printf("Connect “%s” to see your backups", config->label ? config->label : "the backup disk");
        set_list_message("drive-removable-media-symbolic", t,
                         "Your backups are on that disk. Backups start again by themselves when it is connected.", NULL);
    } else if (config->encrypt && !password) {
        set_list_message("dialog-password-symbolic", "The backup password is missing",
                         "Choose the backup disk again in Settings and enter its password.",
                         button("Open Settings", G_CALLBACK(open_settings), NULL, FALSE));
    } else {
        set_list_message(NULL, "Reading your backups…", NULL, NULL);
        load_snapshots();
    }
    return files_box;
}

/* ================================================================================================================
 * Restore points
 * ================================================================================================================ */

static GtkWidget *points_box;
static GHashTable *helper_status;
static struct {
    gboolean running;
    char *what, *text, *error;
    double fraction;
} job;

static void points_rebuild(void);

static GHashTable *read_helper(const char *cmd, GPtrArray **points) {
    GHashTable *h = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    const char *argv[] = {HELPER, cmd, NULL};
    g_autofree char *out = NULL;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL);
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *eq = strchr(lines[i], '=');
        if (!eq)
            continue;
        *eq = '\0';
        if (points && g_str_equal(lines[i], "point"))
            g_ptr_array_add(*points, g_strsplit(eq + 1, "|", 6));
        else
            g_hash_table_replace(h, g_strdup(lines[i]), g_strdup(eq + 1));
    }
    return h;
}

static void job_line(GObject *src, GAsyncResult *res, gpointer data) {
    GSubprocess *p = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
    if (!line) {
        g_subprocess_wait(p, NULL, NULL);
        int status = g_subprocess_get_if_exited(p) ? g_subprocess_get_exit_status(p) : -1;
        if (job.running) {
            job.running = FALSE;
            g_free(job.error);
            job.error = status == 0 ? NULL
                        : status == 126 || status == 127 ? g_strdup("Nothing was changed: an administrator's password is needed.")
                                                         : g_strdup("The restore point helper stopped unexpectedly.");
            points_rebuild();
        }
        g_object_unref(p), g_object_unref(src);
        return;
    }
    if (g_str_has_prefix(line, "PROGRESS ")) {
        char *rest = NULL;
        job.fraction = g_ascii_strtod(line + 9, &rest);
        g_free(job.text);
        job.text = g_strdup(rest && *rest ? rest + 1 : "");
        points_rebuild();
    } else if (g_str_equal(line, "DONE") || g_str_has_prefix(line, "ERROR ")) {
        job.running = FALSE;
        g_free(job.error);
        job.error = g_str_has_prefix(line, "ERROR ") ? g_strdup(line + 6) : NULL;
        gboolean rolled = !job.error && g_strcmp0(job.what, "rollback") == 0;
        points_rebuild();
        if (rolled) {
            GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                                  "Restart now to go back?");
            gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
                                                     "The system goes back to the restore point while the computer "
                                                     "restarts. Save your work in other apps first.");
            gtk_dialog_add_buttons(GTK_DIALOG(d), "Later", GTK_RESPONSE_CANCEL, "Restart Now", GTK_RESPONSE_ACCEPT, NULL);
            add_class(gtk_dialog_get_widget_for_response(GTK_DIALOG(d), GTK_RESPONSE_ACCEPT), "suggested-action");
            if (gtk_dialog_run(GTK_DIALOG(d)) == GTK_RESPONSE_ACCEPT) {
                const char *argv[] = {"systemctl", "reboot", NULL};
                g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
            }
            gtk_widget_destroy(d);
        }
    }
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, job_line, p);
}

static void run_job(const char *what, const char *a, const char *b) {
    if (job.running)
        return;
    const char *argv[] = {"pkexec", HELPER, what, a, b, NULL};
    g_autoptr(GError) error = NULL;
    GSubprocess *p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    if (!p) {
        message(GTK_MESSAGE_ERROR, "The restore point helper could not start", error->message);
        return;
    }
    job.running = TRUE;
    g_free(job.what), g_free(job.text);
    g_clear_pointer(&job.error, g_free);
    job.what = g_strdup(what);
    job.text = g_strdup("Waiting for permission");
    job.fraction = 0.02;
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(p));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, job_line, p);
    points_rebuild();
}

static void create_point(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    run_job("create", "Made by hand", NULL);
}

static void cancel_rollback(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    run_job("cancel-rollback", NULL, NULL);
}

static void restart_now(GtkButton *b, gpointer d) {
    (void)b, (void)d;
    const char *argv[] = {"systemctl", "reboot", NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL);
}

static char *point_when(const char *unix_time) {
    gint64 t = g_ascii_strtoll(unix_time ? unix_time : "0", NULL, 10);
    g_autoptr(GDateTime) d = g_date_time_new_from_unix_local(t);
    return d ? g_date_time_format(d, "%A %-d %B %Y at %H:%M") : g_strdup("");
}

static void delete_point(GtkButton *b, gpointer d) {
    (void)d;
    const char *id = g_object_get_data(G_OBJECT(b), "id");
    GtkWidget *q = gtk_message_dialog_new(GTK_WINDOW(window), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                          "Remove this restore point?");
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(q), "%s", (char *)g_object_get_data(G_OBJECT(b), "title"));
    gtk_dialog_add_buttons(GTK_DIALOG(q), "Cancel", GTK_RESPONSE_CANCEL, "Remove", GTK_RESPONSE_ACCEPT, NULL);
    add_class(gtk_dialog_get_widget_for_response(GTK_DIALOG(q), GTK_RESPONSE_ACCEPT), "destructive-action");
    if (gtk_dialog_run(GTK_DIALOG(q)) == GTK_RESPONSE_ACCEPT)
        run_job("delete", id, NULL);
    gtk_widget_destroy(q);
}

/* Going back: what changes, then the helper. */
static void rollback_point(GtkButton *b, gpointer d) {
    (void)d;
    const char *id = g_object_get_data(G_OBJECT(b), "id");
    const char *when = g_object_get_data(G_OBJECT(b), "when");
    const char *argv[] = {HELPER, "changes", id, NULL};
    g_autofree char *out = NULL;
    g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL);
    g_auto(GStrv) lines = g_strsplit(out ? out : "", "\n", -1);

    GtkWidget *dlg = gtk_dialog_new_with_buttons("Go Back", GTK_WINDOW(window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT |
                                                                                  GTK_DIALOG_USE_HEADER_BAR,
                                                 "Cancel", GTK_RESPONSE_CANCEL, "Go Back", GTK_RESPONSE_ACCEPT, NULL);
    add_class(gtk_dialog_get_widget_for_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT), "suggested-action");
    gtk_window_set_default_size(GTK_WINDOW(dlg), 520, 480);
    GtkWidget *area = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    add_class(area, "bk-dialog");
    gtk_box_set_spacing(GTK_BOX(area), 10);
    GtkWidget *t = tile("edit-undo-symbolic", "blue", 48);
    gtk_widget_set_halign(t, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(area), t, FALSE, FALSE, 4);
    g_autofree char *title = g_strdup_printf("Go back to %s?", when);
    GtkWidget *h = label(title, "bk-dialog-title");
    gtk_label_set_xalign(GTK_LABEL(h), 0.5);
    gtk_label_set_justify(GTK_LABEL(h), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(area), h, FALSE, FALSE, 0);
    GtkWidget *x = label("The system's programs and settings return to how they were then. Files in home folders stay as "
                         "they are. The computer restarts to finish.",
                         "fg-detail");
    gtk_label_set_xalign(GTK_LABEL(x), 0.5);
    gtk_label_set_justify(GTK_LABEL(x), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(area), x, FALSE, FALSE, 0);

    int n = 0;
    GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    add_class(list, "fg-card");
    for (int i = 0; lines[i]; i++) {
        g_auto(GStrv) f = g_strsplit(lines[i], " ", 4);
        if (g_strv_length(f) < 4 || !g_str_equal(f[0], "pkg"))
            continue;
        const char *then = f[2], *now = f[3];
        g_autofree char *change = g_str_equal(then, "-")  ? g_strdup("installed later, will be removed")
                                  : g_str_equal(now, "-") ? g_strdup_printf("removed later, comes back (%s)", then)
                                                          : g_strdup_printf("%s → back to %s", now, then);
        if (n)
            gtk_box_pack_start(GTK_BOX(list), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        add_class(row, "bk-change");
        gtk_box_pack_start(GTK_BOX(row), label(f[1], "bk-change-name"), FALSE, FALSE, 0);
        GtkWidget *c = label(change, "fg-detail");
        gtk_label_set_xalign(GTK_LABEL(c), 1);
        gtk_box_pack_end(GTK_BOX(row), c, TRUE, TRUE, 0);
        gtk_box_pack_start(GTK_BOX(list), row, FALSE, FALSE, 0);
        n++;
    }
    g_autofree char *count = n == 0   ? g_strdup("No software changed since then; settings files still go back.")
                             : n == 1 ? g_strdup("1 package changes:")
                                      : g_strdup_printf("%d packages change:", n);
    gtk_box_pack_start(GTK_BOX(area), label(count, "bk-group-title"), FALSE, FALSE, 6);
    if (n) {
        GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
        gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroll), TRUE);
        gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), 240);
        gtk_container_add(GTK_CONTAINER(scroll), list);
        gtk_box_pack_start(GTK_BOX(area), scroll, TRUE, TRUE, 0);
    } else {
        gtk_widget_destroy(list);
    }
    gtk_widget_show_all(dlg);
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT)
        run_job("rollback", id, NULL);
    gtk_widget_destroy(dlg);
}

static GtkWidget *card_row(GtkWidget *card, GtkWidget *tile_w, const char *title, const char *detail, GtkWidget *trailing) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(card));
    if (kids)
        gtk_box_pack_start(GTK_BOX(card), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    g_list_free(kids);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    add_class(row, "fg-row");
    if (tile_w)
        gtk_box_pack_start(GTK_BOX(row), tile_w, FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(text), label(title, "bk-row-title"), FALSE, FALSE, 0);
    if (detail && *detail)
        gtk_box_pack_start(GTK_BOX(text), label(detail, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    if (trailing)
        gtk_box_pack_end(GTK_BOX(row), trailing, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);
    return row;
}

static GtkWidget *group(GtkWidget *body, const char *title) {
    if (title)
        gtk_box_pack_start(GTK_BOX(body), label(title, "fg-group-title"), FALSE, FALSE, 0);
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    add_class(card, "fg-card");
    gtk_box_pack_start(GTK_BOX(body), card, FALSE, FALSE, 0);
    return card;
}

static void points_rebuild(void) {
    if (!points_box)
        return;
    clear(points_box);
    GPtrArray *points = g_ptr_array_new_with_free_func((GDestroyNotify)g_strfreev);
    if (helper_status)
        g_hash_table_unref(helper_status);
    gboolean have_helper = g_file_test(HELPER, G_FILE_TEST_IS_EXECUTABLE);
    helper_status = have_helper ? read_helper("status", NULL) : g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *unused = have_helper ? read_helper("list", &points) : NULL;
    if (unused)
        g_hash_table_unref(unused);
    const char *mode = g_hash_table_lookup(helper_status, "mode");
    const char *fs = g_hash_table_lookup(helper_status, "filesystem");
    const char *pending = g_hash_table_lookup(helper_status, "pending");
    const char *reason = g_hash_table_lookup(helper_status, "reason");
    const char *other = g_hash_table_lookup(helper_status, "other");
    gboolean on = mode && !g_str_equal(mode, "off");

    GtkWidget *body = points_box;
    /* The hero: what restore points are. */
    GtkWidget *hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    add_class(hero, "fg-card");
    add_class(hero, "bk-status");
    gtk_box_pack_start(GTK_BOX(hero), tile("edit-undo-symbolic", on ? "blue" : NULL, 40), FALSE, FALSE, 0);
    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(text), label(on ? "Restore points are made before every update" : "Restore points are off",
                                            "bk-status-title"),
                       FALSE, FALSE, 0);
    g_autofree char *how =
        !have_helper ? g_strdup("The restore point helper is not installed.")
        : on && g_str_equal(mode, "btrfs")
            ? g_strdup_printf("Btrfs snapshots of the system disk: made in a moment, and they share everything that did not "
                              "change. The newest %s automatic ones are kept.",
                              (char *)g_hash_table_lookup(helper_status, "keep"))
        : on ? g_strdup_printf("Copies of the system on %s. Files that did not change are shared between copies. The newest "
                               "%s automatic ones are kept.",
                               (char *)g_hash_table_lookup(helper_status, "location"),
                               (char *)g_hash_table_lookup(helper_status, "keep"))
             : g_strdup(reason ? reason : "Turn them on in Settings > Backup.");
    gtk_box_pack_start(GTK_BOX(text), label(how, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(hero), text, TRUE, TRUE, 0);
    if (job.running) {
        GtkWidget *bar = gtk_progress_bar_new();
        add_class(bar, "bk-bar");
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(bar), job.fraction);
        gtk_widget_set_size_request(bar, 140, -1);
        gtk_widget_set_valign(bar, GTK_ALIGN_CENTER);
        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
        gtk_widget_set_valign(col, GTK_ALIGN_CENTER);
        gtk_box_pack_start(GTK_BOX(col), bar, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(col), label(job.text, "bk-hint"), FALSE, FALSE, 0);
        gtk_box_pack_end(GTK_BOX(hero), col, FALSE, FALSE, 0);
    } else if (on) {
        gtk_box_pack_end(GTK_BOX(hero), button("Create Restore Point", G_CALLBACK(create_point), NULL, FALSE), FALSE, FALSE, 0);
    } else if (have_helper) {
        gtk_box_pack_end(GTK_BOX(hero), button("Open Settings", G_CALLBACK(open_settings), NULL, FALSE), FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(body), hero, FALSE, FALSE, 0);

    if (job.error) {
        GtkWidget *card = group(body, NULL);
        card_row(card, tile("dialog-warning-symbolic", "orange", 32), "That did not work", job.error, NULL);
    }
    if (other && !g_str_equal(other, "")) {
        GtkWidget *card = group(body, NULL);
        g_autofree char *t = g_strdup_printf("%s is installed too", other);
        card_row(card, tile("dialog-information-symbolic", "gray", 32), t,
                 "It makes its own snapshots before updates. You may want only one of the two.", NULL);
    }
    const char *restored = g_hash_table_lookup(helper_status, "restored");
    if (restored && !pending) {
        GtkWidget *card = group(body, NULL);
        g_autofree char *what = NULL;
        for (guint i = 0; i < points->len; i++) {
            char **f = points->pdata[i];
            if (g_strv_length(f) >= 6 && g_str_equal(f[0], restored)) {
                g_autofree char *w = point_when(f[1]);
                what = g_strdup_printf("The system is back at “%s” from %s.", f[3], w);
            }
        }
        card_row(card, tile("emblem-ok-symbolic", "blue", 32), "Went back at the last start",
                 what ? what : "The system is back at the chosen restore point.", NULL);
    }
    if (pending) {
        GtkWidget *card = group(body, NULL);
        add_class(card, "bk-pending");
        gboolean swapped = g_str_has_prefix(pending, "swap");
        GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        if (!swapped)
            gtk_box_pack_start(GTK_BOX(buttons), button("Cancel", G_CALLBACK(cancel_rollback), NULL, FALSE), FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(buttons), button("Restart Now", G_CALLBACK(restart_now), NULL, TRUE), FALSE, FALSE, 0);
        card_row(card, tile("system-reboot-symbolic", "blue", 32), "Restart to go back",
                 "The system goes back to the chosen restore point when the computer restarts.", buttons);
    }

    g_autofree char *list_title = points->len ? g_strdup_printf("%u restore point%s", points->len, points->len == 1 ? "" : "s")
                                              : g_strdup("Restore points");
    GtkWidget *card = group(body, list_title);
    if (!points->len) {
        card_row(card, tile("document-open-recent-symbolic", NULL, 32), "No restore points yet",
                 on ? "The first one is made before the next update, or now with Create Restore Point."
                    : g_strdup_printf("Your system disk is %s.", fs ? fs : "unknown"),
                 NULL);
    }
    for (int i = (int)points->len - 1; i >= 0; i--) {
        char **f = points->pdata[i];
        if (g_strv_length(f) < 6)
            continue;
        g_autofree char *when = point_when(f[1]);
        gboolean manual = g_str_equal(f[2], "manual");
        g_autofree char *detail = g_strdup_printf("%s · %s packages · Linux %s", when, f[4], f[5]);
        GtkWidget *trail = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *back = button("Go Back…", G_CALLBACK(rollback_point), NULL, FALSE);
        g_object_set_data_full(G_OBJECT(back), "id", g_strdup(f[0]), g_free);
        g_object_set_data_full(G_OBJECT(back), "when", g_strdup(when), g_free);
        gtk_widget_set_sensitive(back, !job.running && !pending);
        GtkWidget *del = gtk_button_new_from_icon_name("user-trash-symbolic", GTK_ICON_SIZE_BUTTON);
        add_class(del, "flat");
        gtk_widget_set_valign(del, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(del, "Remove");
        g_object_set_data_full(G_OBJECT(del), "id", g_strdup(f[0]), g_free);
        g_object_set_data_full(G_OBJECT(del), "title", g_strdup_printf("%s, %s", f[3], when), g_free);
        g_signal_connect(del, "clicked", G_CALLBACK(delete_point), NULL);
        gtk_widget_set_sensitive(del, !job.running);
        gtk_box_pack_start(GTK_BOX(trail), back, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(trail), del, FALSE, FALSE, 0);
        card_row(card,
                 tile(manual ? "bookmark-new-symbolic" : "software-update-available-symbolic", manual ? "indigo" : "blue", 32),
                 f[3], detail, trail);
    }
    g_ptr_array_unref(points);
    gtk_box_pack_start(GTK_BOX(body),
                       label("Restore points hold the system: programs, their settings in /etc and the list of installed "
                             "software. Your own files are in your file backups.",
                             "bk-footnote"),
                       FALSE, FALSE, 4);
    gtk_widget_show_all(points_box);
}

static GtkWidget *points_view(void) {
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget *clamp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    points_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    add_class(points_box, "bk-page");
    gtk_widget_set_size_request(points_box, 640, -1);
    gtk_box_set_center_widget(GTK_BOX(clamp), points_box);
    gtk_container_add(GTK_CONTAINER(scroll), clamp);
    points_rebuild();
    return scroll;
}

/* ================================================================================================================
 * The window
 * ================================================================================================================ */

static void load_css(void) {
    const char *paths[] = {STILLO_SETTINGS_CSS, STILLO_BACKUP_CSS, NULL};
    const char *local = g_getenv("STILLO_BACKUP_CSS_DIR"); /* the source tree, in labs */
    for (int i = 0; paths[i]; i++) {
        g_autofree char *base = g_path_get_basename(paths[i]);
        g_autofree char *alt = local ? g_build_filename(local, base, NULL) : NULL;
        const char *path = alt && g_file_test(alt, G_FILE_TEST_EXISTS) ? alt : paths[i];
        GtkCssProvider *css = gtk_css_provider_new();
        if (gtk_css_provider_load_from_path(css, path, NULL))
            gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                                      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + i);
        g_object_unref(css);
    }
}

static gboolean refresh_points_later(gpointer d) {
    (void)d;
    if (!job.running && points_box && gtk_widget_get_mapped(points_box))
        points_rebuild();
    return G_SOURCE_CONTINUE;
}

static void activate(GtkApplication *app, gpointer d) {
    (void)d;
    if (window) {
        gtk_window_present(GTK_WINDOW(window));
        return;
    }
    load_css();
    config = bk_config_load();
    repo = bk_repo_path(config, TRUE);
    password = config->encrypt && repo ? bk_password_lookup(config) : NULL;
    snaps = g_ptr_array_new_with_free_func(snap_free);

    window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "Backups");
    gtk_window_set_icon_name(GTK_WINDOW(window), "org.stillo.Backup");
    gtk_window_set_default_size(GTK_WINDOW(window), 1040, 700);
    add_class(window, "bk-window");
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    add_class(header, "bk-header");
    stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    GtkWidget *switcher = gtk_stack_switcher_new();
    add_class(switcher, "bk-switcher");
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher), GTK_STACK(stack));
    gtk_header_bar_set_custom_title(GTK_HEADER_BAR(header), switcher);
    GtkWidget *settings = gtk_button_new_from_icon_name("emblem-system-symbolic", GTK_ICON_SIZE_BUTTON);
    gtk_widget_set_tooltip_text(settings, "Backup settings");
    g_signal_connect(settings, "clicked", G_CALLBACK(open_settings), NULL);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), settings);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);
    g_signal_connect(window, "key-press-event", G_CALLBACK(key_pressed), NULL);

    gtk_stack_add_titled(GTK_STACK(stack), files_view(), "files", "Files");
    gtk_stack_add_titled(GTK_STACK(stack), points_view(), "restore-points", "Restore Points");
    gtk_container_add(GTK_CONTAINER(window), stack);
    gtk_widget_show_all(window);
    if (start_page)
        gtk_stack_set_visible_child_name(GTK_STACK(stack), start_page);
    poll_id = g_timeout_add_seconds(1, poll_status, NULL);
    g_timeout_add_seconds(30, refresh_points_later, NULL);
}

int main(int argc, char **argv) {
    gboolean run = FALSE, scheduled = FALSE, stop = FALSE;
    char *setup = NULL, *encrypt = NULL, *compression = NULL;
    GOptionEntry entries[] = {
        {"run", 0, 0, G_OPTION_ARG_NONE, &run, "Back up now", NULL},
        {"scheduled", 0, 0, G_OPTION_ARG_NONE, &scheduled, "Only when a backup is due (the timer)", NULL},
        {"stop", 0, 0, G_OPTION_ARG_NONE, &stop, "Stop a running backup", NULL},
        {"setup", 0, 0, G_OPTION_ARG_FILENAME, &setup, "Back up to FOLDER (password on stdin)", "FOLDER"},
        {"encrypt", 0, 0, G_OPTION_ARG_STRING, &encrypt, "yes or no, with --setup", "yes|no"},
        {"compression", 0, 0, G_OPTION_ARG_STRING, &compression, "auto, max or off, with --setup", "MODE"},
        {"page", 0, 0, G_OPTION_ARG_STRING, &start_page, "files or restore-points", "PAGE"},
        {"folder", 0, 0, G_OPTION_ARG_FILENAME, &start_at, "Show the backups of FOLDER", "FOLDER"},
        {NULL, 0, 0, 0, NULL, NULL, NULL}};
    g_autoptr(GOptionContext) ctx = g_option_context_new("— Stillo Backup");
    g_option_context_add_main_entries(ctx, entries, NULL);
    g_option_context_set_ignore_unknown_options(ctx, TRUE);
    g_autoptr(GError) error = NULL;
    if (!g_option_context_parse(ctx, &argc, &argv, &error)) {
        g_printerr("stillo-backup: %s\n", error->message);
        return 2;
    }
    if (run)
        return bk_cli_run(scheduled);
    if (stop)
        return bk_cli_stop();
    if (setup)
        return bk_cli_setup(setup, g_strcmp0(encrypt, "no") != 0, compression);

    g_set_application_name("Backups");
    g_autoptr(GtkApplication) app = gtk_application_new("org.stillo.Backup", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    return g_application_run(G_APPLICATION(app), 1, argv);
}
