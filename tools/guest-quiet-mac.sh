#!/bin/sh
# Quiet Mac, run inside the virtual Mac (Henge Helper runs it; apply and restore need sudo).
#
# Background work the emulated CPUs pay for and nobody asked for. In the lab and in iPad logs the biggest was macOS
# downloading and unpacking a 13 GB macOS upgrade by itself (nsurlsessiond, StreamingUnzip, mobileassetd: about half of
# the Mac's CPU while it lasts). An upgrade would also bring a macOS this build of Henge was not made for. So: no
# automatic update downloads or installs, and no App Store automatic updates. Software Update can still be run by
# hand; the security-data settings (XProtect and other data files) are left as they are. macOS 15 still checks for
# updates (softwareupdated drops AutomaticCheckEnabled from its file within a minute) and may say one is available.
#
# macOS keeps a download that is already under way going until the Mac restarts (softwareupdated cannot be restarted
# with System Integrity Protection on); after the restart it does not come back and macOS deletes what it had (lab,
# 2026-12-01). Apple's background daemons themselves can't be turned off: launchctl disable of one (accessoryupdaterd)
# was gone after a restart. restore puts back each setting exactly as apply found it.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH
action=${1:-status}
su=/Library/Preferences/com.apple.SoftwareUpdate
store=/Library/Preferences/com.apple.commerce
keys="AutomaticDownload AutomaticallyInstallMacOSUpdates AutomaticallyInstallAppUpdates"
state=/var/db/henge-quiet-mac
original=$state/original

read_bool() { defaults read "$1" "$2" 2>/dev/null || echo absent; }

case "$action" in
    status)
        if [ "$(read_bool $su AutomaticDownload)" = 0 ] && [ "$(read_bool $su AutomaticallyInstallMacOSUpdates)" = 0 ]; then
            echo "Quiet Mac: on"
        else
            echo "Quiet Mac: off"
        fi
        exit 0 ;;
    apply|restore) ;;
    *) echo "Usage: sh $0 [status|apply|restore]" >&2; exit 2 ;;
esac

if [ "$(id -u)" != 0 ]; then
    echo "Run $action with sudo inside the virtual Mac." >&2
    exit 1
fi
(umask 077 && mkdir -p "$state")
if [ "${2:-}" != locked ]; then
    exec /usr/bin/lockf -k "$state/change.lock" /bin/sh "$0" "$action" locked
fi

if [ "$action" = apply ]; then
    if [ ! -f "$original" ]; then
        tmp=$(mktemp "$state/.original.XXXXXXXX")
        for k in $keys; do echo "$su $k $(read_bool $su $k)" >> "$tmp"; done
        echo "$store AutoUpdate $(read_bool $store AutoUpdate)" >> "$tmp"
        mv "$tmp" "$original"
    fi
    for k in $keys; do defaults write $su "$k" -bool false; done
    defaults write $store AutoUpdate -bool false
    echo "Quiet Mac is on. Restart the Mac to stop a download that is already under way."
else
    if [ ! -f "$original" ]; then
        echo "Quiet Mac was not on: nothing to restore."
        exit 0
    fi
    while read -r domain key value; do
        case "$value" in
            absent) defaults delete "$domain" "$key" 2>/dev/null || : ;;
            1) defaults write "$domain" "$key" -bool true ;;
            0) defaults write "$domain" "$key" -bool false ;;
            *) echo "Unexpected saved value for $key: $value" >&2 ;;
        esac
    done < "$original"
    rm -f "$original"
    echo "Quiet Mac is off: automatic updates are as they were."
fi
