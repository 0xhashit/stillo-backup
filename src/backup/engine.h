/* Stillo Backup: the file backup engine shared by the command line (stillo-backup --run, --setup) and the
 * Backups window. Backups are restic repositories: encrypted (AES-256) unless the person turned that off,
 * compressed with zstd, deduplicated, and thinned out the way Time Machine does it.
 *
 * Settings > Backup (stillo-settings) reads the same two key files and starts the command line; it does not
 * link this file. Keep the key names in step with src/settings/backup.c.
 *   ~/.config/stillo/backup.ini         [backup] what to back up, where, how and when
 *   ~/.local/state/stillo/backup.ini    [status] the running backup's progress and the last result */
#ifndef STILLO_BACKUP_ENGINE_H
#define STILLO_BACKUP_ENGINE_H
#include <gio/gio.h>

typedef struct {
    char *path;        /* the repository folder, as last seen */
    char *uuid;        /* the file system of a removable or second disk, so it is found under any mount point */
    char *subdir;      /* the repository folder inside that disk */
    char *label;       /* the disk's name, for people */
    gboolean encrypt;  /* FALSE: restic --insecure-no-password */
    char *compression; /* auto | max | off */
    char *schedule;    /* hourly | daily | weekly | off */
    gboolean on_battery;
    char **folders;    /* absolute paths */
    char **excludes;   /* absolute paths or patterns */
} BkConfig;

BkConfig *bk_config_load(void);
gboolean bk_config_save(BkConfig *config, GError **error);
void bk_config_free(BkConfig *config);
gboolean bk_config_ready(BkConfig *config);
char *bk_config_file(void);
char *bk_state_file(void);

/* The repository folder now: through the disk's UUID when it has one. With mount, a disk that is plugged in
 * but not mounted is mounted (udisks). NULL when the disk is not there. */
char *bk_repo_path(BkConfig *config, gboolean mount);
/* The key under which the password is kept (Secret Service, or a private file without one). */
char *bk_repo_key(BkConfig *config);
char *bk_password_lookup(BkConfig *config);
gboolean bk_password_store(BkConfig *config, const char *password, GError **error);

/* argv and environment for restic with the repository and password. The password goes in the environment,
 * never on the command line. */
GPtrArray *bk_restic_argv(BkConfig *config, const char *command);
char **bk_restic_env(BkConfig *config, const char *repo, const char *password);

/* The status file. */
GKeyFile *bk_state_load(void);
void bk_state_save(GKeyFile *state);

/* The command line. */
int bk_cli_run(gboolean scheduled);
int bk_cli_setup(const char *path, gboolean encrypt, const char *compression);
int bk_cli_stop(void);

/* Human sizes and times. */
char *bk_format_size(guint64 bytes);
char *bk_format_when(gint64 unix_time);

#endif
