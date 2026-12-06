#!/bin/sh
set -eu
export LC_ALL=C

visudo -c
test "$(stat -c '%u:%g %a' /home/void)" = '1000:1000 700'
protected=$(mktemp -d)
acl=$(mktemp /run/permission-check.XXXXXXXX)
trap 'rm -rf "$protected"; rm -f "$acl"' EXIT
chmod 0755 "$protected"
install -d -m 0700 "$protected/private"
printf '%s\n' 'protected' > "$protected/file"
chmod 0600 "$protected/file"

setpriv --reuid void --regid void --init-groups --reset-env /bin/sh -eu -c '
    test "$(id -u)" = 1000
    test "$(id -g)" = 1000
    id -Gn | grep -qw wheel
    file=$(mktemp /home/void/permission-check.XXXXXXXX)
    trap '\''rm -f "$file"'\'' EXIT
    printf "%s\n" owned > "$file"
    test "$(cat "$file")" = owned
    test -r "$file"
    test -w "$file"
    test ! -x "$file"
    test ! -r "$1/file"
    test ! -w "$1/file"
    test ! -x "$1/private"
    if cat "$1/file" > /dev/null; then
        echo "void read a root-only file" >&2
        exit 1
    fi
    if printf "%s\n" changed >> "$1/file"; then
        echo "void wrote a root-only file" >&2
        exit 1
    fi
    if truncate -s 0 "$1/file"; then
        echo "void truncated a root-only file" >&2
        exit 1
    fi
    if chmod 0644 "$1/file"; then
        echo "void changed the mode of a root-owned file" >&2
        exit 1
    fi
    if rm -f "$1/file"; then
        echo "void removed a file from a root-owned directory" >&2
        exit 1
    fi
    if (cd "$1/private"); then
        echo "void entered a root-only directory" >&2
        exit 1
    fi
    if sudo -kn /usr/bin/id -u; then
        echo "sudo accepted an unauthenticated command" >&2
        exit 1
    fi
    if printf "%s\n" wrong-password | sudo -kS -p "" /usr/bin/id -u; then
        echo "sudo accepted the wrong password" >&2
        exit 1
    fi
    test "$(printf "%s\n" void | sudo -kS -p "" /usr/bin/id -u)" = 0
    test "$(printf "%s\n" void | sudo -kS -p "" /usr/bin/cat "$1/file")" = protected
' sh "$protected"

policy=$(sudo -l -U nobody 2>&1) || :
printf '%s\n' "$policy" | grep -F 'User nobody is not allowed to run sudo'
if setpriv --reuid nobody --regid nogroup --clear-groups --reset-env \
    sudo -kn /usr/bin/id -u; then
    echo 'sudo authorized a user outside wheel' >&2
    exit 1
fi
test "$(printf '%s\n' void | setpriv --reuid nobody --regid nogroup \
    --clear-groups --reset-env su - void -c 'id -un')" = void

printf '%s\n' acl-protected > "$acl"
setfacl -m u:void:r "$acl"
test "$(setpriv --reuid void --regid void --init-groups cat "$acl")" = acl-protected
setpriv --reuid void --regid void --init-groups /bin/sh -eu -c '
    test -r "$1"
    test ! -w "$1"
' sh "$acl"
setpriv --reuid nobody --regid nogroup --clear-groups /bin/sh -eu -c '
    test ! -r "$1"
' sh "$acl"
if setpriv --reuid nobody --regid nogroup --clear-groups cat "$acl"; then
    echo 'an unrelated user received access from the ACL mask' >&2
    exit 1
fi
if setpriv --reuid void --regid void --init-groups setfacl -m u:void:rw "$acl"; then
    echo 'void changed an ACL on a root-owned file' >&2
    exit 1
fi
chmod 0600 "$acl"
if setpriv --reuid void --regid void --init-groups cat "$acl"; then
    echo 'chmod failed to restrict the ACL mask' >&2
    exit 1
fi
setfacl -m u:void:r "$acl"
setfacl -b "$acl"
if setpriv --reuid void --regid void --init-groups cat "$acl"; then
    echo 'void kept access after ACL removal' >&2
    exit 1
fi
echo 'systemd: void permissions and sudo authentication passed'
