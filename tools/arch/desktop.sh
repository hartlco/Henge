#!/bin/bash
# Called by configure.sh, with the guest filesystem as working directory.
set -euo pipefail
src=/work/guest
install -Dm755 /build/henge-helper usr/local/bin/henge-helper
install -Dm755 "$src/henge-video" usr/local/bin/henge-video
install -d usr/local/share/henge
rsvg-convert "$src/dawn.svg" -o usr/local/share/henge/dawn.png
install -m644 "$src/profile" home/arch/.bash_profile
cat > home/arch/.bashrc <<'BASHRC'
[[ $- == *i* ]] || return
alias ls='ls --color=auto'
alias grep='grep --color=auto'
PS1='\[\e[1;36m\]\u@\h\[\e[0m\] \[\e[1;34m\]\w\[\e[0m\] \$ '
if [[ -n $HENGE_WELCOME ]]; then
    unset HENGE_WELCOME
    printf '\033[1mArch Linux ARM\033[0m  ·  Wayland\n\n'
    printf 'Open the Henge menu for system usage and your Shared folder.\n'
    printf 'Your files from Henge are in \033[1;36m~/Shared\033[0m.\n'
    printf 'For hardware video conversion, try \033[1;36mhenge-video --help\033[0m.\n'
    if [[ -n $HENGE_OPENGL ]]; then
        printf 'Check Vulkan and OpenGL with \033[1;36mhenge-gpu --check\033[0m.\n'
    fi
    printf '\n'
fi
BASHRC
mkdir -p home/arch/{Shared,.config/{labwc,gtk-3.0,foot,fuzzel,mpv}}
cat > home/arch/.config/mpv/mpv.conf <<'MPV'
# Hardware video decoding and GPU presentation are independent. If the
# Vulkan device is unavailable, the ordinary Wayland output still works.
vo=gpu-next,wlshm
gpu-api=vulkan
gpu-context=waylandvk
ao=alsa
hwdec=vaapi-copy
hwdec-codecs=h264,hevc
vaapi-device=/dev/dri/card0
MPV
cat > home/arch/.config/mimeapps.list <<'MIME'
[Default Applications]
video/mp4=mpv.desktop
video/x-matroska=mpv.desktop
video/webm=mpv.desktop
video/quicktime=mpv.desktop
audio/mpeg=mpv.desktop
audio/flac=mpv.desktop
text/html=firefox.desktop
x-scheme-handler/http=firefox.desktop
x-scheme-handler/https=firefox.desktop
MIME
cat > home/arch/.config/labwc/autostart <<'AUTOSTART'
swaybg -i /usr/local/share/henge/dawn.png -m fill &
henge-helper &
HENGE_WELCOME=1 foot &
AUTOSTART
chmod 0755 home/arch/.config/labwc/autostart
cat > home/arch/.config/labwc/rc.xml <<'XML'
<labwc_config>
  <theme>
    <cornerRadius>9</cornerRadius>
    <font name="DejaVu Sans" size="10"/>
  </theme>
  <placement><policy>center</policy></placement>
  <keyboard>
    <default/>
    <keybind key="W-Return"><action name="Execute" command="foot"/></keybind>
    <keybind key="W-e"><action name="Execute" command="thunar"/></keybind>
    <keybind key="W-space"><action name="Execute" command="fuzzel"/></keybind>
    <keybind key="C-A-t"><action name="Execute" command="foot"/></keybind>
  </keyboard>
  <libinput>
    <device category="default"><accelProfile>flat</accelProfile></device>
  </libinput>
</labwc_config>
XML
cat > home/arch/.config/labwc/menu.xml <<'XML'
<openbox_menu>
  <menu id="root-menu">
    <item label="Applications"><action name="Execute" command="fuzzel"/></item>
    <item label="Terminal"><action name="Execute" command="foot"/></item>
    <item label="Files"><action name="Execute" command="thunar"/></item>
    <item label="Text Editor"><action name="Execute" command="mousepad"/></item>
    <item label="Firefox"><action name="Execute" command="firefox"/></item>
    <separator/>
    <item label="Open Shared Folder"><action name="Execute" command="thunar /home/arch/Shared"/></item>
    <menu id="client-list-combined-menu" label="Windows"/>
  </menu>
</openbox_menu>
XML
cat > home/arch/.config/labwc/themerc-override <<'THEME'
border.width: 1
window.titlebar.padding.width: 4
window.titlebar.padding.height: 3
window.active.border.color: #61758e
window.inactive.border.color: #455166
window.active.title.bg.color: #24334a
window.inactive.title.bg.color: #192437
window.active.label.text.color: #f9fbff
window.inactive.label.text.color: #a5b6cb
window.label.text.justify: center
window.button.width: 30
window.button.height: 27
window.button.hover.bg.color: #ffffff24
window.button.hover.bg.corner-radius: 6
window.active.button.unpressed.image.color: #e8f4ff
window.inactive.button.unpressed.image.color: #a6b0bc
menu.border.color: #495c76
menu.items.bg.color: #182336
menu.items.text.color: #eef4fa
menu.items.active.bg.color: #2265bf
menu.items.active.text.color: #ffffff
menu.items.padding.x: 12
menu.items.padding.y: 7
menu.separator.color: #36445a
THEME
cat > home/arch/.config/fuzzel/fuzzel.ini <<'FUZZEL'
[main]
font=DejaVu Sans:size=12
terminal=foot -e
width=40
lines=8
inner-pad=12
horizontal-pad=24
vertical-pad=18
prompt=❯
[colors]
background=131e30fa
text=e0edffff
match=8bcbffff
selection=29547fff
selection-text=ffffffff
selection-match=aadfffff
border=5c7397ff
[border]
width=1
radius=14
FUZZEL
cat > home/arch/.config/gtk-3.0/settings.ini <<'GTK'
[Settings]
gtk-theme-name=Adwaita
gtk-application-prefer-dark-theme=true
gtk-icon-theme-name=Adwaita
gtk-cursor-theme-name=Adwaita
gtk-font-name=DejaVu Sans 10
gtk-enable-animations=false
GTK
echo 'file:///home/arch/Shared Henge Shared' > home/arch/.config/gtk-3.0/bookmarks
cat > home/arch/.config/foot/foot.ini <<'FOOT'
[main]
font=DejaVu Sans Mono:size=12
initial-window-size-chars=80x22
pad=16x14
[colors-dark]
background=101724
foreground=dee8f5
FOOT
chroot . chown -R arch:arch /home/arch
chown root:root home/arch/Shared
chmod 0555 home/arch/Shared
