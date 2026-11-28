#!/bin/sh
# Remove lowtide and give the screen back to GrumpyScreen.
set -e
LAUNCHER=/etc/init.d/guppyscreen

config-manager ui screen_ui grumpyscreen >/dev/null
/etc/init.d/gui-switcher stop >/dev/null 2>&1 || true
if [ -f "$LAUNCHER.lowtide-bak" ]; then
    mv "$LAUNCHER.lowtide-bak" "$LAUNCHER"
elif grep -q LOWTIDE_LAUNCHER "$LAUNCHER" 2>/dev/null; then
    rm -f "$LAUNCHER"
fi
rm -f /etc/klipper/config/.screen-choice /etc/klipper/config/.lowtide-sound
rm -rf /user-resource/lowtide
/etc/init.d/gui-switcher start >/dev/null 2>&1 || true
echo "lowtide removed; GrumpyScreen is back."
