<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo Backups

Encrypted, compressed file backups on a schedule (restic) with a timeline to restore from, and system restore points before every update (Btrfs snapshots or rsync copies) that you can roll back to from Settings or at boot.

![Restoring files](docs/readme/backup-restore.webp)

![Going back to a restore point](docs/readme/backup-goback.webp)

## Build and install

    meson setup build && meson compile -C build
    makepkg -fi        # Arch and Manjaro: the stillo-backup package

Needs `restic`, `rsync`, GTK 3, json-glib and libsecret, and the `stillo` desktop package for its styles and the Settings > Backup page. How it works: [docs/BACKUP.md](docs/BACKUP.md).

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/backup` and `data/backup`, the same paths as in the desktop tree.
