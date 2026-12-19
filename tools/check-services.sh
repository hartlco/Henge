#!/bin/sh
# Called on demand by Henge Helper or run from Terminal in the same Mac account.
# Read-only. No admin access, network requests, service changes or files written.
set -u
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C
if [ "$(uname -s)" != Darwin ] || [ "$(id -u)" -eq 0 ]; then
    echo 'Run this as the usual logged-in user inside the Henge Mac.' >&2
    exit 2
fi
printf 'Guest macOS %s (%s)\n' "$(sw_vers -productVersion)" "$(sw_vers -buildVersion)"
info="$(dirname "$0")/../Info.plist"
if [ -f "$info" ]; then
    printf 'Helper on disk %s\n' "$(plutil -extract CFBundleVersion raw -o - "$info" 2>/dev/null || echo unknown)"
fi
csrutil status 2>/dev/null || printf 'SIP status unavailable.\n'
gui="gui/$(id -u)"
get_override() {
    [ -n "$1" ] || { printf 'unavailable'; return; }
    printf '%s\n' "$1" | awk -v label="$2" '
        $1=="\"" label "\"" && $2=="=>" {
            if ($3=="disabled" || $3=="true" || $3=="1") d="disabled"
            else if ($3=="enabled" || $3=="false" || $3=="0") d="enabled"
            else d="unrecognized"
        }
        END { print d ? d : "none listed" }'
}
check_job() {
    kind=$1 label=$2
    if [ "$kind" = system ]; then
        domain=system
        value=$(get_override "$system_overrides" "$label")
    else
        domain=$gui
        value=$(get_override "$gui_overrides" "$label")
    fi
    if job=$(launchctl print "$domain/$label" 2>/dev/null); then
        status=$(printf '%s\n' "$job" | awk '
            $1=="state" && $2=="=" && !s { $1=$2=""; sub(/^ +/,""); s=$0 }
            $1=="runs" && $2=="=" && !n { n=$3 }
            END { printf "%s", (s?s:"loaded"); if (n!="") printf ", runs %s",n }')
    else
        status="not listed or not readable"
    fi
    printf '  %s/%s   override=%s   job=%s\n' "$kind" "$label" "$value" "$status"
}
group() {
    key=$1
    shift
    flag=$(defaults read com.henge.helper "HengeServiceOff_$key" 2>/dev/null) || flag='unset or unreadable'
    rev=$(defaults read com.henge.helper "HengeServiceRev_$key" 2>/dev/null) || rev='-'
    printf '\n%s   Helper off=%s   revision=%s\n' "$key" "$flag" "$rev"
    for name in "$@"; do
        seen=no
        for base in /System/Library /Library/Apple/System/Library; do
            for folder in LaunchDaemons LaunchAgents; do
                plist="$base/$folder/com.apple.$name.plist"
                [ -f "$plist" ] || continue
                seen=yes
                label=$(plutil -extract Label raw -o - "$plist" 2>/dev/null) || label="com.apple.$name"
                if [ "$folder" = LaunchDaemons ]; then check_job system "$label"; else check_job gui "$label"; fi
            done
        done
        if [ "$seen" = no ]; then
            printf '  %s has no matching plist. Checking the historical name.\n' "$name"
            check_job system "com.apple.$name"
            check_job gui "com.apple.$name"
        fi
    done
}
read_services() {
    system_overrides=$(launchctl print-disabled system 2>/dev/null) || system_overrides=''
    gui_overrides=$(launchctl print-disabled "$gui" 2>/dev/null) || gui_overrides=''
    group power PerfPowerServices PerfPowerServicesExtended powerlogHelperd
    group sleep wifip2pd seld
    group wireless airportd bluetoothd
}
read_cpu() {
    date -u '+%Y-%m-%d %H:%M:%S UTC   PID  CPU_TIME  NAME'
    ps -axo pid=,time=,comm= | awk '
        { n=$NF; sub(/^.*\//,"",n) }
        n ~ /^(PerfPowerServices|PerfPowerServicesExtended|powerlogHelperd|powerd|wifip2pd|seld|airportd|bluetoothd|launchd|coreaudiod|audioclocksyncd|secinitd|financed|voicebankingd|heard|StatusKitAgent)$/ {printf "%17s %9s  %s\n",$1,$2,n}'
}
printf '\nOverrides and recorded Helper choices can disagree. An idle job can be normal.\n'
printf 'Compare launch counts, PIDs and accumulated CPU time across both readings.\n'
read_services
read_cpu
sleep 10
read_cpu
read_services
