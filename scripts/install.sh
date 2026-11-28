#!/bin/sh
# lowtide installer for OpenCentauri COSMOS (Elegoo Centauri Carbon).
#
#   sh install.sh                 download the latest release binary
#   sh install.sh ./lowtide       install a local binary
#
# COSMOS only starts touchscreen programs it knows by name. lowtide takes the
# "guppyscreen" slot, which has no program on stock COSMOS images, so no COSMOS
# file is replaced. Undo with uninstall.sh.
set -e

DIR=/user-resource/lowtide
LAUNCHER=/etc/init.d/guppyscreen
CHOICE=/etc/klipper/config/.screen-choice
URL=https://github.com/dylan7077/lowtide/releases/latest/download/lowtide-armv7

[ "$(id -u)" = 0 ] || { echo "run as root"; exit 1; }
command -v config-manager >/dev/null || { echo "this does not look like COSMOS (no config-manager)"; exit 1; }

mkdir -p "$DIR"
if [ -n "$1" ]; then
    cp "$1" "$DIR/lowtide.new"
else
    echo "downloading $URL"
    curl -fsSL "$URL" -o "$DIR/lowtide.new"
fi
chmod 755 "$DIR/lowtide.new"
"$DIR/lowtide.new" --version >/dev/null || { echo "binary does not run on this printer"; rm -f "$DIR/lowtide.new"; exit 1; }
mv "$DIR/lowtide.new" "$DIR/lowtide"

[ -f "$DIR/lowtide.env" ] || cat > "$DIR/lowtide.env" <<'EOF'
# Settings for lowtide (read at start).
LOWTIDE_TITLE=KLIPPER
EOF

# keep any existing, foreign launcher in that slot
if [ -f "$LAUNCHER" ] && ! grep -q LOWTIDE_LAUNCHER "$LAUNCHER"; then
    cp "$LAUNCHER" "$LAUNCHER.lowtide-bak"
fi

cat > "$LAUNCHER" <<'EOF'
#!/bin/sh
### BEGIN INIT INFO
# Provides:          guppyscreen
# Description:       LOWTIDE_LAUNCHER - starts lowtide (or GrumpyScreen) via the COSMOS "guppyscreen" UI slot.
#                    /etc/klipper/config/.screen-choice = lowtide (default) | grumpy
### END INIT INFO

DIR=/user-resource/lowtide
PIDFILE=/var/run/gui.pid
choice="$(cat /etc/klipper/config/.screen-choice 2>/dev/null | tr -d '[:space:]')"

case "$1" in
    start)
        if [ "$choice" != "grumpy" ] && [ -x "$DIR/lowtide" ]; then
            [ -f "$DIR/lowtide.env" ] && { set -a; . "$DIR/lowtide.env"; set +a; }
            start-stop-daemon -S -b -m -p "$PIDFILE" -x /bin/sh -- -c "exec $DIR/lowtide > $DIR/lowtide.log 2>&1"
        else
            exec /etc/init.d/grumpyscreen start
        fi
        ;;
    stop)
        start-stop-daemon -K -p "$PIDFILE" -R 10
        rm -f "$PIDFILE"
        ;;
    restart|force-reload)
        $0 stop; sleep 1; $0 start
        ;;
    *) echo "Usage: $0 {start|stop|restart}"; exit 1 ;;
esac
exit 0
EOF
chmod 755 "$LAUNCHER"

echo lowtide > "$CHOICE"
config-manager ui screen_ui guppyscreen >/dev/null
/etc/init.d/gui-switcher restart >/dev/null 2>&1 || true
sleep 2
if [ -f /var/run/gui.pid ] && kill -0 "$(cat /var/run/gui.pid)" 2>/dev/null; then
    echo "lowtide $("$DIR/lowtide" --version | cut -d' ' -f2) is running. Settings: $DIR/lowtide.env"
else
    echo "lowtide did not start; see $DIR/lowtide.log"; exit 1
fi
