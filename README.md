<img src="docs/readme/icon.svg" width="96" height="96" alt="">

# Stillo Backups

Encrypted, compressed file backups on a schedule (restic) with a timeline to restore from, and system restore points before every update (Btrfs snapshots or rsync copies) that you can go back to from Settings or at boot.

![Restoring files](docs/readme/backup-restore.webp)

![Going back to a restore point](docs/readme/backup-goback.webp)

## Install

Add Stillo's signed package repository once ([steps on stillo.org](https://stillo.org/packages.html)), then install the package. On Arch Linux or Manjaro:

    sudo pacman -S stillo-backup

On Ubuntu 24.04, Ubuntu 26.04 or Debian 13 (64-bit PCs):

    sudo apt install stillo-backup

[Stillo Linux](https://github.com/0xhashit/stillo-linux) comes with it. Set it up in Settings > Backup.

## Build from source

    meson setup build && meson compile -C build
    makepkg -fi

Needs `restic`, `rsync`, GTK 3, json-glib and libsecret, and the `stillo` desktop package for its styles and the Settings > Backup page. How it works: [docs/BACKUP.md](docs/BACKUP.md).

## License

Apache-2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).

Part of [Stillo](https://github.com/0xhashit/stillo-desktop). The sources sit at `src/backup` and `data/backup`, the same paths as in the full Stillo tree, so `stillo-linux/tools/assemble-tree` can lay every repository back into one tree.
