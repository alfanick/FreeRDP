# SPDX-License-Identifier: Apache-2.0
# Source alongside signing.sh. Only the trusted host sees private key material.
pacman_sign() {
  local version=$1 revision=$2 package lane file part
  for lane in arch omarchy; do
    test -s "console-rdp-$lane-$version-$revision-x86_64.cdx.json"
    for part in web wasm x11 portal; do
      test -s "console-rdp-share-$version-$lane-$revision-x86_64-$part.tar.xz"
    done
    for package in console-rdp console-rdp-x11 console-rdp-wayland console-rdp-web; do
      file=$package-$lane-$version-$revision-x86_64.pkg.tar.zst
      test -s "$file"
      sign --detach-sign -o "$file.sig" "$file"
      verify "$file.sig" "$file"
    done
  done
}

pacman_verify() {
  local file=$1
  awk -v name="$file" '$2==name{print $1 "  " name;n++}END{exit n!=1}' SHA256SUMS |
    sha256sum --check --strict --quiet
}

pacman_repositories() (
  set -euo pipefail
  local input=$1 site=$2 version=$3 revision=1 lane package file dir db part
  if [[ -f "$input/pacman/revision" ]]; then
    revision=$(cat "$input/pacman/revision")
    [[ $revision =~ ^[1-9][0-9]*$ && $revision -ge 2 ]]
    cd "$input/pacman"
  else
    cd "$input/console-rdp-v$version"
  fi
  verify SHA256SUMS.asc SHA256SUMS
  local names=(console-rdp console-rdp-x11 console-rdp-wayland)
  if [[ -f $site/share.sh ]] || grep -q '  console-rdp-web-arch-' SHA256SUMS; then
    names+=(console-rdp-web)
    for lane in arch omarchy; do
      for part in web wasm x11 portal; do
        awk -v file="console-rdp-share-$version-$lane-$revision-x86_64-$part.tar.xz" \
          '$2==file{n++}END{exit n!=1}' SHA256SUMS
      done
    done
    mkdir -p "$site/share/$version"
    cp SHA256SUMS SHA256SUMS.asc "$site/share/$version/"
  fi
  for lane in arch omarchy; do
    dir=$site/pacman/$lane/x86_64
    mkdir -p "$dir"
    for package in "${names[@]}"; do
      file=$package-$lane-$version-$revision-x86_64.pkg.tar.zst
      pacman_verify "$file"
      pacman_verify "$file.sig"
      verify "$file.sig" "$file"
      cp "$file" "$file.sig" "$dir/"
    done
    # pacman expects the short names. Pages cannot depend on repo-add's
    # symlinks. Export just the two databases as regular files.
    docker run --rm --network none -v "$dir:/packages:ro" -w /tmp docker.io/library/archlinux:base \
      bash -euc 'repo-add --include-sigs console-rdp.db.tar.gz /packages/*.pkg.tar.zst >&2
                 tar -cf - console-rdp.db.tar.gz console-rdp.files.tar.gz' |
      tar -xC "$dir" --no-same-owner -f - console-rdp.db.tar.gz console-rdp.files.tar.gz
    for db in "$dir/console-rdp.db" "$dir/console-rdp.files"; do
      mv "$db.tar.gz" "$db"
      sign --detach-sign -o "$db.sig" "$db"
      verify "$db.sig" "$db"
    done
  done
)

pacman_check() {
  docker run --rm --network none -v "$1:/site:ro" -v "$PWD:/src:ro" \
    docker.io/library/archlinux:base bash /src/packaging/console-rdp/check-repositories
}
