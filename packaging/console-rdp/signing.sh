#!/usr/bin/env bash
# Adapted from GPT Printer, MIT. See LICENSE.gpt-printer.
# Shared signing functions. Always source from a new, isolated job.
prepare_key() {
    export GNUPGHOME
    GNUPGHOME=$(mktemp -d)
    trap 'gpgconf --kill gpg-agent; rm -rf "$GNUPGHOME"' EXIT
    if [[ ${1:-} == --test ]]; then
        # Exercise the same protected signing-subkey layout as the release jobs.
        local test_gpg=(gpg --batch --pinentry-mode loopback --passphrase "${GPG_PASSPHRASE:?missing test passphrase}")
        "${test_gpg[@]}" --quick-generate-key 'CI signing test <test@example.invalid>' rsa3072 cert 1d
        GPG_FINGERPRINT=$(gpg --batch --with-colons --list-keys | awk -F: '$1=="fpr"{print $10;exit}')
        "${test_gpg[@]}" --quick-add-key "$GPG_FINGERPRINT" rsa3072 sign 1d
    else
        [[ ${GPG_FINGERPRINT:?missing signing fingerprint} =~ ^[A-F0-9]{40}$ ]]
        printf '%s\n' "${GPG_PRIVATE_KEY:?missing armored signing key}" | gpg --batch --import
    fi
    printf '%s\n' "${GPG_PASSPHRASE:-}" > "$GNUPGHOME/passphrase"
    unset GPG_PRIVATE_KEY GPG_PASSPHRASE
    gpg --batch --export-options export-minimal --export "$GPG_FINGERPRINT" > "$GNUPGHOME/pinned.gpg"
    test -s "$GNUPGHOME/pinned.gpg"
}

sign() {
    gpg --batch --yes --pinentry-mode loopback --passphrase-file "$GNUPGHOME/passphrase" \
        --digest-algo SHA256 --local-user "$GPG_FINGERPRINT" "$@"
}

verify() {
    gpgv --keyring "$GNUPGHOME/pinned.gpg" "$@"
}

sign_release_tag() {
  local tag=$1 message=$2
  if git show-ref --verify --quiet "refs/tags/$tag"; then
    [[ $(git rev-parse "$tag^{commit}") == "$(git rev-parse HEAD)" ]]
  else
    cat > "$GNUPGHOME/sign-tag" <<'GPG'
#!/bin/sh
exec gpg --batch --pinentry-mode loopback --passphrase-file "$GNUPGHOME/passphrase" "$@"
GPG
    chmod 700 "$GNUPGHOME/sign-tag"
    git -c user.name='Console RDP releases' -c user.email=33990+alfanick@users.noreply.github.com \
        -c gpg.program="$GNUPGHOME/sign-tag" tag -s -u "$GPG_FINGERPRINT" -m "$message" "$tag"
  fi
  git verify-tag "$tag"
}
