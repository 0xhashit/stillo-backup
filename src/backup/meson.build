# Stillo Backup: the Backups app and the backup command line (stillo-backup), and system restore points
# (data/backup). Packaged on its own (packaging/arch: stillo-backup).
backup_share = get_option('datadir') / 'stillo'
executable('stillo-backup', ['main.c', 'engine.c'],
  dependencies: [dependency('gtk+-3.0'), dependency('gio-unix-2.0'), dependency('json-glib-1.0'), dependency('libsecret-1')],
  c_args: ['-DSTILLO_LIBEXEC="' + (get_option('prefix') / get_option('libexecdir') / 'stillo') + '"',
           '-DSTILLO_SETTINGS_CSS="' + (get_option('prefix') / backup_share / 'settings.css') + '"',
           '-DSTILLO_BACKUP_CSS="' + (get_option('prefix') / backup_share / 'backup.css') + '"'],
  install: true)
install_data('backup.css', install_dir: backup_share)
install_data('org.stillo.Backup.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Backup.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
