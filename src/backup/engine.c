/* Stillo Backup engine: configuration, the repository and its password, restic, and the command line.
 * See engine.h for the files it keeps. */
#define _GNU_SOURCE
#include "engine.h"

#include <errno.h>
#include <fcntl.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <libsecret/secret.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#define GROUP "backup"

/* ---- configuration ------------------------------------------------------------------------------------------ */

char *bk_config_file(void) { return g_build_filename(g_get_user_config_dir(), "stillo", "backup.ini", NULL); }
char *bk_state_file(void) { return g_build_filename(g_get_user_state_dir(), "stillo", "backup.ini", NULL); }

static char **default_excludes(void) {
    const char *home = g_get_home_dir();
    GPtrArray *a = g_ptr_array_new();
    g_ptr_array_add(a, g_build_filename(home, ".cache", NULL));
    g_ptr_array_add(a, g_build_filename(home, ".local", "share", "Trash", NULL));
    g_ptr_array_add(a, g_build_filename(home, ".var", "app", "*", "cache", NULL));
    g_ptr_array_add(a, g_build_filename(home, ".local", "share", "Steam", "steamapps", NULL));
    g_ptr_array_add(a, g_build_filename(home, ".local", "share", "containers", NULL));
    g_ptr_array_add(a, g_strdup("*.tmp"));
    g_ptr_array_add(a, NULL);
    return (char **)g_ptr_array_free(a, FALSE);
}

static char *get_str(GKeyFile *k, const char *key, const char *fallback) {
    char *v = g_key_file_get_string(k, GROUP, key, NULL);
    if (v && *v)
        return v;
    g_free(v);
    return g_strdup(fallback);
}

BkConfig *bk_config_load(void) {
    BkConfig *c = g_new0(BkConfig, 1);
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *file = bk_config_file();
    g_key_file_load_from_file(k, file, G_KEY_FILE_NONE, NULL);
    c->path = get_str(k, "repository", NULL);
    c->uuid = get_str(k, "disk-uuid", NULL);
    c->subdir = get_str(k, "disk-folder", NULL);
    c->label = get_str(k, "disk-name", NULL);
    /* Before 2026-12-15 a network share (no file-system UUID) was saved with its mount point as the "UUID", so the
       disk was never found. Such a folder is found by its path. */
    gboolean repaired = FALSE;
    if (c->uuid && (strchr(c->uuid, '/') || !*c->uuid) && c->path) {
        g_clear_pointer(&c->uuid, g_free);
        g_clear_pointer(&c->subdir, g_free);
        if (c->label && strchr(c->label, '/')) {
            char *name = g_path_get_basename(c->label);
            g_free(c->label);
            c->label = name;
        }
        repaired = TRUE;
    }
    c->encrypt = g_key_file_has_key(k, GROUP, "encrypt", NULL) ? g_key_file_get_boolean(k, GROUP, "encrypt", NULL) : TRUE;
    c->compression = get_str(k, "compression", "auto");
    c->schedule = get_str(k, "schedule", "hourly");
    c->on_battery =
        g_key_file_has_key(k, GROUP, "on-battery", NULL) ? g_key_file_get_boolean(k, GROUP, "on-battery", NULL) : TRUE;
    c->folders = g_key_file_get_string_list(k, GROUP, "folders", NULL, NULL);
    if (!c->folders || !c->folders[0]) {
        g_strfreev(c->folders);
        c->folders = g_new0(char *, 2);
        c->folders[0] = g_strdup(g_get_home_dir());
    }
    if (g_key_file_has_key(k, GROUP, "exclude", NULL))
        c->excludes = g_key_file_get_string_list(k, GROUP, "exclude", NULL, NULL);
    if (!c->excludes)
        c->excludes = default_excludes();
    if (!g_strv_contains((const char *const *)(const char *[]){"auto", "max", "off", NULL}, c->compression))
        g_free(c->compression), c->compression = g_strdup("auto");
    if (!g_strv_contains((const char *const *)(const char *[]){"hourly", "daily", "weekly", "off", NULL}, c->schedule))
        g_free(c->schedule), c->schedule = g_strdup("hourly");
    if (repaired) {
        bk_config_save(c, NULL);
        /* The "waiting" note came from the wrong check; the next run sets it again if the folder is really away. */
        GKeyFile *st = bk_state_load();
        if (g_key_file_remove_key(st, "status", "waiting-for-disk", NULL))
            bk_state_save(st);
        g_key_file_free(st);
    }
    return c;
}

gboolean bk_config_ready(BkConfig *c) { return c && (c->path || c->uuid); }

gboolean bk_config_save(BkConfig *c, GError **error) {
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *file = bk_config_file();
    g_key_file_load_from_file(k, file, G_KEY_FILE_KEEP_COMMENTS, NULL);
#define SET(key, v) ((v) ? g_key_file_set_string(k, GROUP, key, v) : (void)g_key_file_remove_key(k, GROUP, key, NULL))
    SET("repository", c->path);
    SET("disk-uuid", c->uuid);
    SET("disk-folder", c->subdir);
    SET("disk-name", c->label);
    SET("compression", c->compression);
    SET("schedule", c->schedule);
#undef SET
    g_key_file_set_boolean(k, GROUP, "encrypt", c->encrypt);
    g_key_file_set_boolean(k, GROUP, "on-battery", c->on_battery);
    g_key_file_set_string_list(k, GROUP, "folders", (const char *const *)c->folders, g_strv_length(c->folders));
    g_key_file_set_string_list(k, GROUP, "exclude", (const char *const *)c->excludes, g_strv_length(c->excludes));
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    return g_key_file_save_to_file(k, file, error);
}

void bk_config_free(BkConfig *c) {
    if (!c)
        return;
    g_free(c->path), g_free(c->uuid), g_free(c->subdir), g_free(c->label), g_free(c->compression), g_free(c->schedule);
    g_strfreev(c->folders), g_strfreev(c->excludes);
    g_free(c);
}

/* ---- the repository ------------------------------------------------------------------------------------------ */

/* Where a block device is mounted, from /proc/self/mountinfo (first mount wins). */
static char *mount_point_of(const char *device) {
    g_autofree char *real = realpath(device, NULL);
    if (!real)
        return NULL;
    g_autofree char *info = NULL;
    if (!g_file_get_contents("/proc/self/mountinfo", &info, NULL, NULL))
        return NULL;
    g_auto(GStrv) lines = g_strsplit(info, "\n", -1);
    for (int i = 0; lines[i]; i++) {
        /* id parent maj:min root mountpoint opts ... - fstype source superopts */
        g_auto(GStrv) f = g_strsplit(lines[i], " ", -1);
        guint n = g_strv_length(f), dash = 0;
        for (guint j = 0; j < n; j++)
            if (g_str_equal(f[j], "-"))
                dash = j;
        if (!dash || dash + 2 >= n || n < 5 || !g_str_equal(f[3], "/"))
            continue;
        g_autofree char *src = realpath(f[dash + 2], NULL);
        if (src && g_str_equal(src, real)) {
            /* mountinfo escapes spaces as \040 */
            GString *s = g_string_new(NULL);
            for (const char *p = f[4]; *p; p++) {
                if (p[0] == '\\' && g_ascii_isdigit(p[1]) && g_ascii_isdigit(p[2]) && g_ascii_isdigit(p[3])) {
                    g_string_append_c(s, (char)((p[1] - '0') * 64 + (p[2] - '0') * 8 + (p[3] - '0')));
                    p += 3;
                } else {
                    g_string_append_c(s, *p);
                }
            }
            return g_string_free(s, FALSE);
        }
    }
    return NULL;
}

char *bk_repo_path(BkConfig *c, gboolean mount) {
    if (!bk_config_ready(c))
        return NULL;
    if (c->uuid) {
        g_autofree char *dev = g_strdup_printf("/dev/disk/by-uuid/%s", c->uuid);
        if (!g_file_test(dev, G_FILE_TEST_EXISTS))
            return NULL;
        g_autofree char *at = mount_point_of(dev);
        if (!at && mount) {
            const char *argv[] = {"udisksctl", "mount", "-b", dev, "--no-user-interaction", NULL};
            g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                         NULL, NULL, NULL, NULL, NULL, NULL);
            at = mount_point_of(dev);
        }
        if (!at)
            return NULL;
        char *path = g_build_filename(at, c->subdir ? c->subdir : "", NULL);
        return path;
    }
    return g_file_test(c->path, G_FILE_TEST_IS_DIR) ? g_strdup(c->path) : NULL;
}

char *bk_repo_key(BkConfig *c) {
    return c->uuid ? g_strdup_printf("uuid=%s:%s", c->uuid, c->subdir ? c->subdir : "") : g_strdup(c->path);
}

static const SecretSchema *schema(void) {
    static const SecretSchema s = {"org.stillo.Backup",
                                   SECRET_SCHEMA_NONE,
                                   {{"repository", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}},
                                   0, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    return &s;
}

/* Without a Secret Service the password is kept in a file only this person can read. */
static char *password_file(BkConfig *c) {
    g_autofree char *key = bk_repo_key(c);
    g_autofree char *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
    g_autofree char *name = g_strdup_printf("backup-%.16s.key", sum);
    return g_build_filename(g_get_user_config_dir(), "stillo", name, NULL);
}

char *bk_password_lookup(BkConfig *c) {
    g_autofree char *key = bk_repo_key(c);
    g_autoptr(GError) error = NULL;
    char *pw = secret_password_lookup_sync(schema(), NULL, &error, "repository", key, NULL);
    if (pw) {
        char *copy = g_strdup(pw);
        secret_password_free(pw);
        return copy;
    }
    g_autofree char *file = password_file(c);
    char *text = NULL;
    if (g_file_get_contents(file, &text, NULL, NULL))
        return g_strchomp(text);
    return NULL;
}

gboolean bk_password_store(BkConfig *c, const char *password, GError **error) {
    g_autofree char *key = bk_repo_key(c);
    g_autofree char *label = g_strdup_printf("Stillo Backup on %s", c->label ? c->label : key);
    g_autoptr(GError) secret_error = NULL;
    if (secret_password_store_sync(schema(), SECRET_COLLECTION_DEFAULT, label, password, NULL, &secret_error, "repository",
                                   key, NULL))
        return TRUE;
    g_autofree char *file = password_file(c);
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    int fd = g_open(file, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "The password could not be kept: %s",
                    secret_error ? secret_error->message : g_strerror(errno));
        return FALSE;
    }
    gboolean ok = write(fd, password, strlen(password)) == (ssize_t)strlen(password);
    close(fd);
    return ok;
}

GPtrArray *bk_restic_argv(BkConfig *c, const char *command) {
    GPtrArray *a = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(a, g_strdup("restic"));
    g_ptr_array_add(a, g_strdup(command));
    if (!c->encrypt)
        g_ptr_array_add(a, g_strdup("--insecure-no-password"));
    return a;
}

char **bk_restic_env(BkConfig *c, const char *repo, const char *password) {
    char **env = g_get_environ();
    env = g_environ_unsetenv(env, "RESTIC_PASSWORD_FILE");
    env = g_environ_unsetenv(env, "RESTIC_PASSWORD_COMMAND");
    env = g_environ_setenv(env, "RESTIC_REPOSITORY", repo, TRUE);
    if (c->encrypt && password)
        env = g_environ_setenv(env, "RESTIC_PASSWORD", password, TRUE);
    else
        env = g_environ_unsetenv(env, "RESTIC_PASSWORD");
    env = g_environ_setenv(env, "RESTIC_PROGRESS_FPS", "2", TRUE);
    return env;
}

/* ---- status ------------------------------------------------------------------------------------------------- */

GKeyFile *bk_state_load(void) {
    GKeyFile *k = g_key_file_new();
    g_autofree char *file = bk_state_file();
    g_key_file_load_from_file(k, file, G_KEY_FILE_NONE, NULL);
    return k;
}

void bk_state_save(GKeyFile *k) {
    g_autofree char *file = bk_state_file();
    g_autofree char *dir = g_path_get_dirname(file);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(k, file, NULL); /* g_file_set_contents: written beside and renamed */
}

/* ---- sizes and times ----------------------------------------------------------------------------------------- */

char *bk_format_size(guint64 bytes) { return g_format_size(bytes); }

char *bk_format_when(gint64 t) {
    if (t <= 0)
        return g_strdup("never");
    g_autoptr(GDateTime) then = g_date_time_new_from_unix_local(t);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    gint64 secs = g_date_time_difference(now, then) / G_TIME_SPAN_SECOND;
    if (secs < 60)
        return g_strdup("just now");
    if (secs < 3600)
        return g_strdup_printf(secs < 120 ? "%d minute ago" : "%d minutes ago", (int)(secs / 60));
    int day_then = g_date_time_get_day_of_year(then), day_now = g_date_time_get_day_of_year(now);
    gboolean same_year = g_date_time_get_year(then) == g_date_time_get_year(now);
    g_autofree char *clock = g_date_time_format(then, "%H:%M");
    if (same_year && day_then == day_now)
        return g_strdup_printf("today at %s", clock);
    if (same_year && day_then == day_now - 1)
        return g_strdup_printf("yesterday at %s", clock);
    if (secs < 6 * 86400)
        return g_date_time_format(then, "%A at %H:%M");
    return g_date_time_format(then, same_year ? "%-d %B at %H:%M" : "%-d %B %Y");
}

/* ---- running restic ----------------------------------------------------------------------------------------- */

typedef void (*LineFunc)(const char *line, gpointer data);

typedef struct {
    GMainLoop *loop;
    GSubprocess *process;
    LineFunc on_line;
    gpointer data;
    GString *errors;
    int pending;
} Run;

static void append_line(const char *line, gpointer data) { g_string_append_printf(data, "%s\n", line); }

static GSubprocess *current_child;
static gboolean cancelled;

static void run_check_done(Run *r) {
    if (--r->pending == 0)
        g_main_loop_quit(r->loop);
}

static void read_out(GObject *src, GAsyncResult *res, gpointer data) {
    Run *r = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
    if (!line) {
        run_check_done(r);
        return;
    }
    if (r->on_line)
        r->on_line(line, r->data);
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, read_out, r);
}

static void read_err(GObject *src, GAsyncResult *res, gpointer data) {
    Run *r = data;
    g_autofree char *line = g_data_input_stream_read_line_finish_utf8(G_DATA_INPUT_STREAM(src), res, NULL, NULL);
    if (!line) {
        run_check_done(r);
        return;
    }
    if (r->errors->len < 4000)
        g_string_append_printf(r->errors, "%s\n", line);
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(src), G_PRIORITY_DEFAULT, NULL, read_err, r);
}

static void waited(GObject *src, GAsyncResult *res, gpointer data) {
    g_subprocess_wait_finish(G_SUBPROCESS(src), res, NULL);
    run_check_done(data);
}

/* Runs restic to the end; returns its exit status (-1 when it could not start) and its error output. */
static int run_restic(GPtrArray *argv, char **env, LineFunc on_line, gpointer data, char **errors) {
    g_ptr_array_add(argv, NULL);
    g_autoptr(GSubprocessLauncher) l =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    g_subprocess_launcher_set_environ(l, env);
    g_autoptr(GError) error = NULL;
    GSubprocess *p = g_subprocess_launcher_spawnv(l, (const char *const *)argv->pdata, &error);
    g_ptr_array_remove_index(argv, argv->len - 1);
    if (!p) {
        if (errors)
            *errors = g_strdup(error->message);
        return -1;
    }
    Run r = {g_main_loop_new(NULL, FALSE), p, on_line, data, g_string_new(NULL), 3};
    current_child = p;
    GDataInputStream *out = g_data_input_stream_new(g_subprocess_get_stdout_pipe(p));
    GDataInputStream *err = g_data_input_stream_new(g_subprocess_get_stderr_pipe(p));
    g_data_input_stream_read_line_async(out, G_PRIORITY_DEFAULT, NULL, read_out, &r);
    g_data_input_stream_read_line_async(err, G_PRIORITY_DEFAULT, NULL, read_err, &r);
    g_subprocess_wait_async(p, NULL, waited, &r);
    g_main_loop_run(r.loop);
    current_child = NULL;
    int status = g_subprocess_get_if_exited(p) ? g_subprocess_get_exit_status(p) : -1;
    if (errors)
        *errors = g_string_free(r.errors, FALSE);
    else
        g_string_free(r.errors, TRUE);
    g_object_unref(out), g_object_unref(err), g_object_unref(p);
    g_main_loop_unref(r.loop);
    return status;
}

static gboolean on_signal(gpointer data) {
    (void)data;
    cancelled = TRUE;
    if (current_child)
        g_subprocess_send_signal(current_child, SIGINT);
    return G_SOURCE_CONTINUE;
}

/* restic's own words are long; keep its first useful line. */
static char *short_error(const char *errors, int status) {
    if (status == 12)
        return g_strdup("The password does not open this backup.");
    if (status == 10)
        return g_strdup("There is no backup on this disk any more.");
    if (status == 11)
        return g_strdup("The backup disk is busy with another backup.");
    g_auto(GStrv) lines = g_strsplit(errors ? errors : "", "\n", -1);
    for (int i = 0; lines[i]; i++) {
        char *l = g_strstrip(lines[i]);
        if (*l && !g_str_has_prefix(l, "Load(") && !g_str_has_prefix(l, "Save(") && !g_str_has_prefix(l, "using parent"))
            return g_strdup(g_str_has_prefix(l, "Fatal: ") ? l + 7 : l);
    }
    return g_strdup_printf("restic stopped (%d).", status);
}

/* ---- the backup -------------------------------------------------------------------------------------------- */

typedef struct {
    GKeyFile *state;
    gint64 last_save;
    char *first_error;
    int read_errors;
} Progress;

static void save_progress(Progress *p, gboolean force) {
    gint64 now = g_get_monotonic_time();
    if (!force && now - p->last_save < 500 * 1000)
        return;
    p->last_save = now;
    bk_state_save(p->state);
}

static void on_backup_line(const char *line, gpointer data) {
    Progress *p = data;
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, line, -1, NULL))
        return;
    JsonNode *root = json_parser_get_root(parser);
    if (!JSON_NODE_HOLDS_OBJECT(root))
        return;
    JsonObject *o = json_node_get_object(root);
    const char *type = json_object_get_string_member_with_default(o, "message_type", "");
    GKeyFile *s = p->state;
    if (g_str_equal(type, "status")) {
        g_key_file_set_string(s, "status", "phase", "copying");
        g_key_file_set_double(s, "status", "fraction", json_object_get_double_member_with_default(o, "percent_done", 0));
        g_key_file_set_int64(s, "status", "files-done", json_object_get_int_member_with_default(o, "files_done", 0));
        g_key_file_set_int64(s, "status", "files-total", json_object_get_int_member_with_default(o, "total_files", 0));
        g_key_file_set_int64(s, "status", "bytes-done", json_object_get_int_member_with_default(o, "bytes_done", 0));
        g_key_file_set_int64(s, "status", "bytes-total", json_object_get_int_member_with_default(o, "total_bytes", 0));
        g_key_file_set_int64(s, "status", "seconds-left", json_object_get_int_member_with_default(o, "seconds_remaining", -1));
        JsonArray *cur = json_object_has_member(o, "current_files") ? json_object_get_array_member(o, "current_files") : NULL;
        if (cur && json_array_get_length(cur))
            g_key_file_set_string(s, "status", "current", json_array_get_string_element(cur, 0));
        save_progress(p, FALSE);
    } else if (g_str_equal(type, "summary")) {
        g_key_file_set_int64(s, "status", "last-files-new", json_object_get_int_member_with_default(o, "files_new", 0));
        g_key_file_set_int64(s, "status", "last-files-changed", json_object_get_int_member_with_default(o, "files_changed", 0));
        g_key_file_set_int64(s, "status", "last-added", json_object_get_int_member_with_default(o, "data_added_packed",
                                                         json_object_get_int_member_with_default(o, "data_added", 0)));
        g_key_file_set_int64(s, "status", "last-total", json_object_get_int_member_with_default(o, "total_bytes_processed", 0));
        g_key_file_set_string(s, "status", "last-snapshot", json_object_get_string_member_with_default(o, "snapshot_id", ""));
    } else if (g_str_equal(type, "error")) {
        p->read_errors++;
        if (!p->first_error) {
            JsonObject *e = json_object_has_member(o, "error") ? json_object_get_object_member(o, "error") : NULL;
            p->first_error = g_strdup_printf("%s: %s", json_object_get_string_member_with_default(o, "item", "?"),
                                             e ? json_object_get_string_member_with_default(e, "message", "") : "");
        }
    }
}

static void notify(const char *title, const char *body) {
    const char *argv[] = {"notify-send", "--app-name=Backup", "--icon=org.stillo.Backup", title, body, NULL};
    g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                  NULL, NULL, NULL, NULL);
}

static void finish(GKeyFile *s, const char *error) {
    g_key_file_remove_key(s, "status", "running", NULL);
    g_key_file_remove_key(s, "status", "pid", NULL);
    g_key_file_remove_key(s, "status", "current", NULL);
    g_key_file_remove_key(s, "status", "phase", NULL);
    g_key_file_remove_key(s, "status", "fraction", NULL);
    g_key_file_remove_key(s, "status", "seconds-left", NULL);
    g_key_file_set_int64(s, "status", "last-attempt", g_get_real_time() / G_USEC_PER_SEC);
    if (error)
        g_key_file_set_string(s, "status", "last-error", error);
    else
        g_key_file_remove_key(s, "status", "last-error", NULL);
    bk_state_save(s);
}

static int lock_fd = -1;
static gboolean take_lock(void) {
    g_autofree char *file = g_build_filename(g_get_user_runtime_dir(), "stillo-backup.lock", NULL);
    lock_fd = g_open(file, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    return lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) == 0;
}

static gboolean on_battery(void) {
    int status = 0;
    const char *argv[] = {"systemd-ac-power", NULL};
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL, &status, NULL))
        return FALSE;
    return g_spawn_check_wait_status(status, NULL) == FALSE;
}

static gint64 interval_of(const char *schedule) {
    return g_str_equal(schedule, "hourly") ? 3600 : g_str_equal(schedule, "daily") ? 86400 : 7 * 86400;
}

int bk_cli_run(gboolean scheduled) {
    g_autoptr(GKeyFile) s = bk_state_load();
    BkConfig *c = bk_config_load();
    int rc = 0;
    if (!bk_config_ready(c)) {
        if (!scheduled)
            g_printerr("stillo-backup: no backup disk is chosen yet (Settings > Backup).\n");
        bk_config_free(c);
        return scheduled ? 0 : 1;
    }
    if (!take_lock()) {
        g_printerr("stillo-backup: a backup is already running.\n");
        bk_config_free(c);
        return 0;
    }
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    if (scheduled) {
        gint64 last = g_key_file_get_int64(s, "status", "last-success", NULL);
        if (g_str_equal(c->schedule, "off") || now - last < interval_of(c->schedule) - 120 ||
            (!c->on_battery && on_battery())) {
            bk_config_free(c);
            return 0;
        }
    }
    g_autofree char *repo = bk_repo_path(c, TRUE);
    if (!repo) {
        g_key_file_set_boolean(s, "status", "waiting-for-disk", TRUE);
        bk_state_save(s);
        if (!scheduled)
            g_printerr("stillo-backup: the backup disk %s is not connected.\n", c->label ? c->label : "");
        bk_config_free(c);
        return scheduled ? 0 : 1;
    }
    g_key_file_remove_key(s, "status", "waiting-for-disk", NULL);
    g_autofree char *password = c->encrypt ? bk_password_lookup(c) : NULL;
    if (c->encrypt && !password) {
        finish(s, "The backup password is missing. Choose the backup disk again in Settings > Backup.");
        if (scheduled)
            notify("Backup did not run", "The backup password is missing. Open Settings > Backup to enter it.");
        bk_config_free(c);
        return 1;
    }

    g_unix_signal_add(SIGTERM, on_signal, NULL);
    g_unix_signal_add(SIGINT, on_signal, NULL);
    g_key_file_set_boolean(s, "status", "running", TRUE);
    g_key_file_set_int64(s, "status", "pid", getpid());
    g_key_file_set_int64(s, "status", "started", now);
    g_key_file_set_string(s, "status", "phase", "preparing");
    g_key_file_set_double(s, "status", "fraction", 0);
    g_key_file_remove_key(s, "status", "current", NULL);
    bk_state_save(s);

    /* Exclusions go in a file: there can be many, and patterns with spaces. The repository itself is never
     * backed up into itself. */
    g_autofree char *exclude_file = NULL;
    int fd = g_file_open_tmp("stillo-backup-exclude-XXXXXX", &exclude_file, NULL);
    if (fd >= 0) {
        GString *text = g_string_new(NULL);
        for (int i = 0; c->excludes[i]; i++)
            g_string_append_printf(text, "%s\n", c->excludes[i]);
        g_string_append_printf(text, "%s\n", repo);
        if (write(fd, text->str, text->len) < 0)
            g_printerr("stillo-backup: could not write the exclusions\n");
        close(fd);
        g_string_free(text, TRUE);
    }
    g_auto(GStrv) env = bk_restic_env(c, repo, password);
    GPtrArray *argv = bk_restic_argv(c, "backup");
    const char *extra[] = {"--json", "--exclude-caches", "--tag", "stillo", "--host", g_get_host_name(), NULL};
    for (int i = 0; extra[i]; i++)
        g_ptr_array_add(argv, g_strdup(extra[i]));
    g_ptr_array_add(argv, g_strdup_printf("--compression=%s", c->compression));
    if (exclude_file)
        g_ptr_array_add(argv, g_strdup_printf("--exclude-file=%s", exclude_file));
    for (int i = 0; c->folders[i]; i++)
        if (g_file_test(c->folders[i], G_FILE_TEST_EXISTS))
            g_ptr_array_add(argv, g_strdup(c->folders[i]));

    Progress p = {.state = s};
    g_autofree char *errors = NULL;
    int status = run_restic(argv, env, on_backup_line, &p, &errors);
    g_ptr_array_unref(argv);
    if (exclude_file)
        g_unlink(exclude_file);

    if (cancelled) {
        finish(s, "The backup was stopped.");
        rc = 1;
    } else if (status == 0 || status == 3) {
        /* 3: some files could not be read; the rest is backed up. */
        g_key_file_set_int64(s, "status", "last-success", now);
        if (status == 3 && p.first_error) {
            g_autofree char *w = g_strdup_printf(p.read_errors == 1 ? "%d file could not be read: %s"
                                                                     : "%d files could not be read, such as %s",
                                                 p.read_errors, p.first_error);
            g_key_file_set_string(s, "status", "last-warning", w);
        } else {
            g_key_file_remove_key(s, "status", "last-warning", NULL);
        }
        /* Thin out old backups once a day: every hourly backup of the last day, one a day for a month, one a
         * week for a year, then one a month. */
        gint64 last_thin = g_key_file_get_int64(s, "status", "last-thinned", NULL);
        if (now - last_thin > 20 * 3600 && !cancelled) {
            g_key_file_set_string(s, "status", "phase", "thinning");
            bk_state_save(s);
            GPtrArray *f = bk_restic_argv(c, "forget");
            const char *fx[] = {"--tag", "stillo", "--host", g_get_host_name(), "--keep-hourly", "24", "--keep-daily", "30",
                                "--keep-weekly", "52", "--keep-monthly", "240", "--prune", NULL};
            for (int i = 0; fx[i]; i++)
                g_ptr_array_add(f, g_strdup(fx[i]));
            if (run_restic(f, env, NULL, NULL, NULL) == 0)
                g_key_file_set_int64(s, "status", "last-thinned", now);
            g_ptr_array_unref(f);
        }
        /* How many backups there are now, the oldest one, and the disk's space. */
        GPtrArray *l = bk_restic_argv(c, "snapshots");
        g_ptr_array_add(l, g_strdup("--json"));
        g_ptr_array_add(l, g_strdup("--no-lock"));
        g_ptr_array_add(l, g_strdup("--tag=stillo"));
        g_ptr_array_add(l, g_strdup_printf("--host=%s", g_get_host_name()));
        GString *json = g_string_new(NULL);
        if (run_restic(l, env, append_line, json, NULL) == 0) {
            g_autoptr(JsonParser) parser = json_parser_new();
            if (json_parser_load_from_data(parser, json->str, -1, NULL) &&
                JSON_NODE_HOLDS_ARRAY(json_parser_get_root(parser))) {
                JsonArray *a = json_node_get_array(json_parser_get_root(parser));
                g_key_file_set_integer(s, "status", "backups", json_array_get_length(a));
                if (json_array_get_length(a)) {
                    const char *t = json_object_get_string_member_with_default(json_array_get_object_element(a, 0), "time", "");
                    g_autoptr(GDateTime) d = g_date_time_new_from_iso8601(t, NULL);
                    if (d)
                        g_key_file_set_int64(s, "status", "oldest", g_date_time_to_unix(d));
                }
            }
        }
        g_ptr_array_unref(l);
        g_string_free(json, TRUE);
        g_autoptr(GFile) file = g_file_new_for_path(repo);
        g_autoptr(GFileInfo) fs = g_file_query_filesystem_info(file, "filesystem::*", NULL, NULL);
        if (fs) {
            g_key_file_set_uint64(s, "status", "disk-free", g_file_info_get_attribute_uint64(fs, G_FILE_ATTRIBUTE_FILESYSTEM_FREE));
            g_key_file_set_uint64(s, "status", "disk-size", g_file_info_get_attribute_uint64(fs, G_FILE_ATTRIBUTE_FILESYSTEM_SIZE));
        }
        finish(s, NULL);
    } else {
        g_autofree char *why = status < 0 ? g_strdup("restic is not installed.") : short_error(errors, status);
        finish(s, why);
        if (scheduled)
            notify("Backup failed", why);
        g_printerr("stillo-backup: %s\n", errors && *errors ? errors : why);
        rc = 1;
    }
    g_free(p.first_error);
    bk_config_free(c);
    return rc;
}

/* ---- setup ----------------------------------------------------------------------------------------------------- */

/* One field of a findmnt -P line (KEY="value", with \xNN escapes). */
static char *findmnt_field(const char *line, const char *key) {
    g_autofree char *needle = g_strdup_printf("%s=\"", key);
    const char *p = NULL;
    for (const char *q = line; (q = strstr(q, needle)); q++)
        if (q == line || q[-1] == ' ') {
            p = q + strlen(needle);
            break;
        }
    if (!p)
        return NULL;
    GString *s = g_string_new(NULL);
    for (; *p && *p != '"'; p++) {
        if (p[0] == '\\' && p[1] == 'x' && g_ascii_isxdigit(p[2]) && g_ascii_isxdigit(p[3])) {
            g_string_append_c(s, (char)(g_ascii_xdigit_value(p[2]) * 16 + g_ascii_xdigit_value(p[3])));
            p += 3;
        } else {
            g_string_append_c(s, *p);
        }
    }
    return g_string_free(s, FALSE);
}

/* The file system UUID and mount point of a folder, when it is on a disk other than the system's. A network share
   or any other mount without a block device keeps no UUID: it is found by its path. */
static void disk_of(const char *path, char **uuid, char **mount, char **label) {
    *uuid = *mount = *label = NULL;
    const char *argv[] = {"findmnt", "-n", "-P", "-o", "UUID,TARGET,LABEL,SOURCE", "-T", path, NULL};
    g_autofree char *out = NULL;
    if (!g_spawn_sync(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL,
                      NULL) ||
        !out)
        return;
    /* Stacked mounts (an automount with the real mount on top) give several lines: the last one is on top. */
    g_auto(GStrv) lines = g_strsplit(g_strstrip(out), "\n", -1);
    guint n = g_strv_length(lines);
    if (!n)
        return;
    const char *line = lines[n - 1];
    g_autofree char *id = findmnt_field(line, "UUID"), *target = findmnt_field(line, "TARGET"),
                    *name = findmnt_field(line, "LABEL"), *source = findmnt_field(line, "SOURCE");
    if (!target || !*target)
        return;
    /* The system's own disks are found by path; a second disk by its UUID, wherever it is mounted. */
    if (id && *id && source && g_str_has_prefix(source, "/dev/") && !g_str_equal(target, "/") &&
        !g_str_equal(target, "/home") && !g_str_has_prefix(target, "/boot")) {
        *uuid = g_strdup(id);
        *mount = g_strdup(target);
    }
    if (name && *name)
        *label = g_strdup(name);
    else if (g_str_equal(target, "/"))
        *label = g_strdup("This computer");
    else
        *label = g_path_get_basename(target);
}

int bk_cli_setup(const char *path, gboolean encrypt, const char *compression) {
    /* The password, when one is used, is the first line on stdin. */
    g_autofree char *password = NULL;
    if (encrypt) {
        char buf[1024];
        if (!fgets(buf, sizeof buf, stdin)) {
            g_print("ERROR A password is needed for an encrypted backup.\n");
            return 1;
        }
        buf[strcspn(buf, "\n")] = '\0';
        password = g_strdup(buf);
        explicit_bzero(buf, sizeof buf);
        if (!*password) {
            g_print("ERROR A password is needed for an encrypted backup.\n");
            return 1;
        }
    }
    if (g_mkdir_with_parents(path, 0700) != 0) {
        g_print("ERROR The folder could not be made: %s\n", g_strerror(errno));
        return 1;
    }
    BkConfig *c = bk_config_load();
    g_clear_pointer(&c->path, g_free);
    g_clear_pointer(&c->uuid, g_free);
    g_clear_pointer(&c->subdir, g_free);
    g_clear_pointer(&c->label, g_free);
    /* Resolve symbolic links (such as ~/NAS pointing at a share), so the path is relative to the real mount. */
    char *real = realpath(path, NULL);
    c->path = real ? g_strdup(real) : g_canonicalize_filename(path, NULL);
    free(real);
    char *mount = NULL;
    disk_of(c->path, &c->uuid, &mount, &c->label);
    if (c->uuid && mount) {
        const char *rel = c->path + strlen(mount);
        while (*rel == '/')
            rel++;
        c->subdir = g_strdup(rel);
    }
    g_free(mount);
    c->encrypt = encrypt;
    if (compression)
        g_free(c->compression), c->compression = g_strdup(compression);
    g_auto(GStrv) env = bk_restic_env(c, c->path, password);

    g_autofree char *config_file = g_build_filename(c->path, "config", NULL);
    g_autofree char *errors = NULL;
    int status;
    if (g_file_test(config_file, G_FILE_TEST_EXISTS)) {
        /* A backup is already there (another computer, or this one before): open it with the password. */
        g_print("PROGRESS 0.3 Opening the backup on the disk\n");
        GPtrArray *a = bk_restic_argv(c, "cat");
        g_ptr_array_add(a, g_strdup("config"));
        g_ptr_array_add(a, g_strdup("--no-lock"));
        status = run_restic(a, env, NULL, NULL, &errors);
        g_ptr_array_unref(a);
        if (status != 0) {
            g_autofree char *why = status == 12 || (errors && strstr(errors, "wrong password"))
                                       ? g_strdup(encrypt ? "The password does not open the backup on this disk."
                                                          : "The backup on this disk is encrypted: turn on encryption and enter its password.")
                                   : status < 0 ? g_strdup("restic is not installed.")
                                                : short_error(errors, status);
            g_print("ERROR %s\n", why);
            bk_config_free(c);
            return 1;
        }
    } else {
        GDir *dir = g_dir_open(c->path, 0, NULL);
        gboolean empty = dir && !g_dir_read_name(dir);
        if (dir)
            g_dir_close(dir);
        if (!empty) {
            g_print("ERROR This folder already holds other files. Choose an empty folder or a whole disk.\n");
            bk_config_free(c);
            return 1;
        }
        g_print("PROGRESS 0.3 Preparing the backup disk\n");
        GPtrArray *a = bk_restic_argv(c, "init");
        status = run_restic(a, env, NULL, NULL, &errors);
        g_ptr_array_unref(a);
        if (status != 0) {
            g_print("ERROR %s\n", status < 0 ? "restic is not installed." : short_error(errors, status));
            bk_config_free(c);
            return 1;
        }
    }
    g_print("PROGRESS 0.8 Saving the password\n");
    g_autoptr(GError) error = NULL;
    if (encrypt && !bk_password_store(c, password, &error)) {
        g_print("ERROR %s\n", error->message);
        bk_config_free(c);
        return 1;
    }
    if (!bk_config_save(c, &error)) {
        g_print("ERROR %s\n", error->message);
        bk_config_free(c);
        return 1;
    }
    /* A new disk starts a new history. */
    g_autoptr(GKeyFile) s = bk_state_load();
    g_key_file_remove_group(s, "status", NULL);
    bk_state_save(s);
    g_print("DONE\n");
    explicit_bzero(password ? password : (char[1]){0}, password ? strlen(password) : 0);
    bk_config_free(c);
    return 0;
}

int bk_cli_stop(void) {
    g_autoptr(GKeyFile) s = bk_state_load();
    gint64 pid = g_key_file_get_int64(s, "status", "pid", NULL);
    if (pid > 1 && kill((pid_t)pid, SIGTERM) == 0)
        return 0;
    return 1;
}
