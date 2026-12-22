#!/system/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Starts a new guest in the host's language. The host application passes the
# language of its person once, for a guest that has not finished its first
# start (ro.boot.kernarium.language: the tag Android itself stores when the
# language is chosen in the Setup Wizard, such as ja, ar-EG or zh-Hans-CN), and
# this script, which init runs before the framework starts, stores it as the
# guest's language setting (persist.sys.locale). The framework reads that
# setting as it starts, so the wizard's first screen is in the language and
# nothing restarts. The wizard still offers every language.
#
# It changes nothing unless all of these hold, and a guest that has been set up
# never meets the last two:
#  - the tag is of the form the host sends: a language of two or three lower
#    case letters, then optionally a script (Latn) and a region (US, 419), each
#    after one hyphen;
#  - the guest holds no language setting yet;
#  - Android has never run on this data. The platform records no "provisioned"
#    property, so the stand-in is the package database the framework writes
#    first (/data/system/packages.xml, its backup and its reserve copy): an
#    absent one is told from one that cannot be read, which counts as present.
# The script logs one line (tag kernarium_language) for what it did, never the
# language itself, and nothing here can fail a boot.

logtag=kernarium_language

note() {
    log -t "$logtag" -p i "$*"
}

# Whether $1 is a tag of the form above: the language, then what follows its
# hyphen. The host and this script read the same golden vectors
# (tests/unit/andarium/fixtures/language-tags.txt).
valid_tag() {
    case "$1" in
        [a-z][a-z][a-z]-*) rest=${1#???-} ;;
        [a-z][a-z]-*) rest=${1#??-} ;;
        [a-z][a-z][a-z] | [a-z][a-z]) return 0 ;;
        *) return 1 ;;
    esac
    case "$rest" in
        [A-Z][a-z][a-z][a-z]) return 0 ;;
        [A-Z][A-Z] | [0-9][0-9][0-9]) return 0 ;;
        [A-Z][a-z][a-z][a-z]-[A-Z][A-Z] | [A-Z][a-z][a-z][a-z]-[0-9][0-9][0-9]) return 0 ;;
    esac
    return 1
}

language=$(getprop ro.boot.kernarium.language)
# The launch gave none: the guest is set up, a recovery boot, the standalone
# launcher, an older host application.
[ -n "$language" ] || exit 0

if ! valid_tag "$language"; then
    note "ignoring the host's language: not a language tag"
    exit 0
fi

if [ -n "$(getprop persist.sys.locale)" ]; then
    note "keeping the language stored in the guest"
    exit 0
fi

# Android has run on this data when its package database exists. Only the
# system's own "No such file or directory" counts as absent; anything else,
# permission denied included, leaves the guest alone.
for database in /data/system/packages.xml /data/system/packages-backup.xml \
    /data/system/packages.xml.reservecopy; do
    found=$(ls -d "$database" 2>&1)
    case "$found" in
        *"No such file or directory"*) ;;
        *)
            note "keeping the guest's language: Android has run on this data ($found)"
            exit 0
            ;;
    esac
done

setprop persist.sys.locale "$language"
if [ "$(getprop persist.sys.locale)" = "$language" ]; then
    note "a new guest starts in the host's language"
else
    note "could not store the host's language"
fi
exit 0
