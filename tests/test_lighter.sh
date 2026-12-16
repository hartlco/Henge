# Sourced by test_share in a shell with no host utilities on PATH.
# The two functions under test come from the HTTP response bodies.
[ "$PATH" = /dev/null ] || exit 1
set -f
killall() { :; }
osascript() { :; }
ls() { :; }
head() { :; }
test() {
    [ "$*" = "-d /System/Applications/Launchpad.app" ] || exit 1
    [ "$launchpad" = yes ]
}

defaults() {
    # Model the preferences and their records in Henge's own domain.
    case "$2/$3" in
        com.apple.dock/mineffect) key=dock; value=$dock ;;
        -g/QLPanelAnimationDuration) key=panel; value=$panel ;;
        com.apple.dock/springboard-show-duration) key=show; value=$show ;;
        com.apple.dock/springboard-hide-duration) key=hide; value=$hide ;;
        co.hartl.henge.lighter/mineffect) key=saved_dock; value=$saved_dock ;;
        co.hartl.henge.lighter/QLPanelAnimationDuration) key=saved_panel; value=$saved_panel ;;
        co.hartl.henge.lighter/springboard-show-duration) key=saved_show; value=$saved_show ;;
        co.hartl.henge.lighter/springboard-hide-duration) key=saved_hide; value=$saved_hide ;;
        com.apple.dock/|-g/) [ "$fail" != read ]; return ;;
        *) return 0 ;;
    esac
    case "$1" in
        read) [ "$value" != missing ] || return 1; echo "$value"; return ;;
        delete) value=missing ;;
        write) value=$5 ;;
        *) return 1 ;;
    esac
    [ "$fail" != "$key" ] || return 1
    case "$key" in
        dock) dock=$value ;;
        panel) panel=$value ;;
        saved_dock) saved_dock=$value ;;
        saved_panel) saved_panel=$value ;;
        show) show=$value ;;
        hide) hide=$value ;;
        saved_show) saved_show=$value ;;
        saved_hide) saved_hide=$value ;;
    esac
}

expect() {
    actual="$dock $panel $saved_dock $saved_panel"
    if [ "$actual" != "$*" ]; then
        echo "Expected '$*', got '$actual'" >&2
        exit 1
    fi
}

expect_launchpad() {
    actual="$show $hide $saved_show $saved_hide"
    if [ "$actual" != "$*" ]; then
        echo "Expected Launchpad '$*', got '$actual'" >&2
        exit 1
    fi
}

on() { lighten >/dev/null </dev/null; }
off() { unlighten >/dev/null </dev/null; }
dock=missing panel=missing saved_dock=missing saved_panel=missing fail=
launchpad=no show=missing hide=missing saved_show=missing saved_hide=missing
off
on
on
expect scale 0 absent absent
expect_launchpad missing missing missing missing
off
off
expect missing missing missing missing

dock=genie panel=0.75
on
on
expect scale 0.75 genie missing
off
expect genie 0.75 missing missing

dock=scale panel=0
on
off
expect scale 0 missing missing
dock=custom
on
expect custom 0 missing missing

# Preserve edits and deletions made while Lighter is active.
dock=missing panel=missing
on
dock=genie panel=0.5
on
off
expect genie 0.5 missing missing
panel=missing
on
dock=missing panel=missing
off
expect missing missing missing missing

# No changes without a readable domain or a saved original.
fail=read
on
expect missing missing missing missing
fail=saved_dock
on
expect missing 0 missing absent
fail=dock
on
expect missing 0 missing absent
fail=
on
expect scale 0 absent absent
fail=panel
off
expect missing 0 missing absent
fail=
off
expect missing missing missing missing

# Only set Launchpad keys on a Mac with Launchpad. Undo still works
# after an OS update removes the app. Preserve each custom duration.
launchpad=yes
on
on
expect_launchpad 0 0 absent absent
launchpad=no
off
off
expect_launchpad missing missing missing missing
launchpad=yes show=0.25
on
expect_launchpad 0.25 0 missing absent
hide=0.4
on
off
expect_launchpad 0.25 0.4 missing missing
show=missing hide=missing fail=saved_show
on
expect_launchpad missing 0 missing absent
fail=hide
off
expect_launchpad missing 0 missing absent
fail=
off
expect_launchpad missing missing missing missing
