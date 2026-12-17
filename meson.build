# stillo-backup on its own. The same folders also build inside the Stillo desktop tree, whose meson.build picks
# them up when they are present (see stillo-linux/tools/assemble-tree).
project('stillo-backup', 'c', version: '0.1.0', meson_version: '>=1.3',
        default_options: ['c_std=c17', 'warning_level=2'])
subdir('src/backup')
system_backend = run_command(find_program('data/platform/stillo-platform'), 'packages', check: true).stdout().strip()
subdir('data/backup')
