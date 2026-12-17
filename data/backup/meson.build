# Stillo Backup: system restore points (stillo-backup-helper, the native package hook, the boot-time rollback) and the
# user timer for file backups. Packaged with src/backup as stillo-backup.
backup_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
backup_conf = configuration_data()
backup_conf.set('LIBEXEC', backup_libexec)
backup_conf.set('BINDIR', get_option('prefix') / get_option('bindir'))
backup_conf.set('SYSCONFDIR', get_option('prefix') / get_option('sysconfdir'))
configure_file(input: 'stillo-backup-helper.in', output: 'stillo-backup-helper', configuration: backup_conf,
               install: true, install_dir: backup_libexec, install_mode: 'rwxr-xr-x')
configure_file(input: 'stillo-backup-rollback.service.in', output: 'stillo-backup-rollback.service',
               configuration: backup_conf, install: true, install_dir: get_option('prefix') / 'lib/systemd/system')
foreach unit : ['stillo-backup.service', 'stillo-backup-now.service']
  configure_file(input: unit + '.in', output: unit, configuration: backup_conf, install: true,
                 install_dir: get_option('prefix') / 'lib/systemd/user')
endforeach
install_data('stillo-backup.timer', install_dir: get_option('prefix') / 'lib/systemd/user')
if system_backend == 'pacman'
  foreach hook : ['05-stillo-restore-point.hook', '05-stillo-restore-point-remove.hook']
    configure_file(input: hook + '.in', output: hook, configuration: backup_conf, install: true,
                   install_dir: get_option('prefix') / 'share/libalpm/hooks')
  endforeach
elif system_backend == 'apt'
  install_data('stillo-apt-snapshot', install_dir: backup_libexec, install_mode: 'rwxr-xr-x')
  configure_file(input: 'apt.conf.in', output: '80stillo-backup', configuration: backup_conf,
                 install: true, install_dir: get_option('sysconfdir') / 'apt/apt.conf.d')
endif
configure_file(input: 'org.stillo.backup.policy.in', output: 'org.stillo.backup.policy', configuration: backup_conf,
               install: true, install_dir: get_option('datadir') / 'polkit-1/actions')
install_data('backup.conf', install_dir: get_option('sysconfdir') / 'stillo')
install_data('../../docs/BACKUP.md', install_dir: get_option('datadir') / 'doc/stillo-backup')
