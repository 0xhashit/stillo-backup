# Builds stillo-backup from this checkout:  makepkg -f
# Each build gets a date-based version, so pacman -U always treats it as an upgrade.
pkgname=stillo-backup
pkgver=0.1.0
pkgrel=1
pkgdesc='Stillo Backups: encrypted file backups on a schedule (restic) with a timeline to restore from, and system restore points before every update with rollback'
arch=('x86_64')
url='https://stillo.org'
license=('Apache-2.0')
depends=(stillo 'restic>=0.17' rsync gtk3 glib2 json-glib libsecret polkit pacman systemd util-linux)
makedepends=(meson ninja pkgconf gtk3 json-glib libsecret)
optdepends=(
  'btrfs-progs: restore points as Btrfs snapshots when the system disk is Btrfs'
  'udisks2: mounting the backup disk by itself when it is plugged in'
  'gnome-keyring: keeps the backup password (any Secret Service provider works)'
  'libnotify: a notification when a scheduled backup fails'
)
backup=('etc/stillo/backup.conf')
install=stillo-backup.install
options=(!debug)

_tree="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" 2>/dev/null && pwd)"
[[ -f "$_tree/meson.build" ]] || _tree="${startdir:-.}"

pkgver() {
  local base
  base=$(sed -n "s/^project('stillo-backup', *'c', *version: *'\([^']*\)'.*/\1/p" "$_tree/meson.build")
  printf '%s.r%s' "${base:-0}" "$(date -u +%Y%m%d.%H%M%S)"
}

build() {
  meson setup "$srcdir/build" "$_tree" \
    --prefix /usr --libexecdir lib --sbindir bin \
    --buildtype plain --auto-features enabled --wrap-mode nodownload -D b_pie=true
  meson compile -C "$srcdir/build"
}

package() {
  meson install -C "$srcdir/build" --destdir "$pkgdir" --no-rebuild
  install -Dm644 "$_tree/NOTICE" "$pkgdir/usr/share/licenses/$pkgname/NOTICE"
}
