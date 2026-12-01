#!/bin/sh
# Quiet Mac, run inside the virtual Mac (Henge Helper runs it; apply, restore and remove-updates need sudo).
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
#
# remove-updates is for updates macOS already downloaded and keeps until they are installed: MobileAsset's storage
# (/System/Library/AssetsV2: the macOS update, the recovery and SFR updates, finished or in downloadDir), which System
# Integrity Protection keeps even root from deleting. It turns Quiet Mac on and restarts the Mac: at that restart macOS
# deletes them itself (lab, 2026-12-01: 2.8 GB finished macOS 15.8.3 download, 3.8 GB SFR update and 1.6 GB of a
# recovery download, all gone; free space 31.5 -> 39.6 GB). downloads (no password) says how much they take. With
# Henge's disk passing discards through, the space goes back to the iPad too.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH
action=${1:-status}
su=/Library/Preferences/com.apple.SoftwareUpdate
store=/Library/Preferences/com.apple.commerce
keys="AutomaticDownload AutomaticallyInstallMacOSUpdates AutomaticallyInstallAppUpdates"
state=/var/db/henge-quiet-mac
original=$state/original
assets=/System/Library/AssetsV2
kinds="MacSoftwareUpdate MacRecoveryOSUpdate SFRSoftwareUpdate"

read_bool() { defaults read "$1" "$2" 2>/dev/null || echo absent; }

# KB of downloaded updates in MobileAsset's storage (readable by anyone).
downloads_kb() {
    total=0
    for k in $kinds; do
        for d in "$assets"/downloadDir/com_apple_MobileAsset_$k.* "$assets"/com_apple_MobileAsset_$k/*.asset; do
            [ -d "$d" ] || continue
            kb=$(du -sk "$d" 2>/dev/null | awk '{print $1}') || kb=0
            total=$((total + ${kb:-0}))
        done
    done
    echo "$total"
}

case "$action" in
    status)
        if [ "$(read_bool $su AutomaticDownload)" = 0 ] && [ "$(read_bool $su AutomaticallyInstallMacOSUpdates)" = 0 ]; then
            echo "Quiet Mac: on"
        else
            echo "Quiet Mac: off"
        fi
        exit 0 ;;
    downloads)
        echo "Downloaded updates: $(( $(downloads_kb) / 1024 )) MB"
        exit 0 ;;
    apply|restore|remove-updates) ;;
    *) echo "Usage: sh $0 [status|downloads|apply|restore|remove-updates]" >&2; exit 2 ;;
esac

if [ "$(id -u)" != 0 ]; then
    echo "Run $action with sudo inside the virtual Mac." >&2
    exit 1
fi
(umask 077 && mkdir -p "$state")
if [ "${2:-}" != locked ]; then
    exec /usr/bin/lockf -k "$state/change.lock" /bin/sh "$0" "$action" locked
fi

quiet_on() {
    if [ ! -f "$original" ]; then
        tmp=$(mktemp "$state/.original.XXXXXXXX")
        for k in $keys; do echo "$su $k $(read_bool $su $k)" >> "$tmp"; done
        echo "$store AutoUpdate $(read_bool $store AutoUpdate)" >> "$tmp"
        mv "$tmp" "$original"
    fi
    for k in $keys; do defaults write $su "$k" -bool false; done
    defaults write $store AutoUpdate -bool false
}

case "$action" in
    apply)
        quiet_on
        echo "Quiet Mac is on. Restart the Mac to stop a download that is already under way." ;;
    remove-updates)
        quiet_on
        echo "Quiet Mac is on. $(( $(downloads_kb) / 1024 )) MB of downloaded updates go when the Mac restarts: restarting now."
        shutdown -r now ;;
    restore)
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
        echo "Quiet Mac is off: automatic updates are as they were." ;;
esac
