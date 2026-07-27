#!/bin/bash
#
# start-gui-session.sh — entrypoint for Dockerfile.linux-gui.
#
# Boots a virtual desktop (Xvfb + openbox + xterm), starts a VNC server AND a
# noVNC (browser-based) front end so a human can connect and drive it, seeds
# a small config + history so the popup isn't empty on first open, then runs
# the daemon in the foreground (so its logs show up in `docker logs`).

set -e

echo "Starting virtual X server..."
Xvfb :99 -screen 0 1280x800x24 &
sleep 1
export DISPLAY=:99

echo "Starting window manager (openbox)..."
openbox &
sleep 1

echo "Starting a terminal (xterm) so you have somewhere to copy text from..."
xterm -geometry 100x30+40+40 &

# xterm/bash doesn't bind Ctrl+V to paste (readline treats it as
# quoted-insert instead), so it can't show a synthesized auto-paste landing
# as visible text. This plain GTK entry does bind Ctrl+V like any normal GUI
# text field — click into it before selecting an entry in the popup to see
# the pasted text actually appear.
echo "Starting a GTK paste-test window so you can see auto-paste land..."
paste-target &

# Default to Ctrl+Alt+V rather than the project default Cmd+Shift+V: a genuine
# Super keypress is not reliably deliverable through every VNC client, whereas
# Ctrl+Alt+V any client can send unambiguously.
#
# Override without rebuilding:  docker run -e CBM_HOTKEY=ctrl+alt+f9 ...
# Useful for checking whether a particular key actually reaches the X11 grab
# when pressed for real, which synthesised input cannot always answer.
CBM_HOTKEY="${CBM_HOTKEY:-ctrl+alt+v}"

mkdir -p "$HOME/.local/share/clipboard-manager"
cat > "$HOME/.local/share/clipboard-manager/config.txt" <<EOF
hotkey=${CBM_HOTKEY}
EOF

# Seed a little history so the popup isn't empty the first time you open it.
cat > "$HOME/.local/share/clipboard-manager/history.txt" <<EOF
1700000003|this is a seeded test entry
1700000002|copy anything in the xterm window to add more entries
1700000001|press ${CBM_HOTKEY} to open the popup
EOF

echo "Starting VNC server on port 5900 (no password)..."
# -rfbversion 3.8 forces the modern RFB handshake instead of falling back to
# the legacy 3.3 negotiation some clients (notably macOS's native Screen
# Sharing app) request by default — that legacy path is a known cause of
# Screen Sharing hanging on "Connecting…" against x11vnc. noVNC (started
# below) doesn't have this problem at all since it's an unrelated client
# implementation, so it's the recommended connection method regardless.
x11vnc -display :99 -forever -shared -nopw -rfbport 5900 -rfbversion 3.8 &

echo "Starting noVNC (browser-based VNC client) on port 6080..."
websockify --web=/usr/share/novnc 6080 localhost:5900 &

echo ""
echo "======================================================================"
echo " Ready. Recommended: open this in any browser, no extra software:"
echo "   open http://localhost:6080/vnc.html?autoconnect=true"
echo ""
echo " Alternative: a native VNC client on port 5900, e.g. macOS:"
echo "   open vnc://localhost:5900"
echo " (native Screen Sharing has a known compatibility hang with x11vnc on"
echo " some setups — if it sticks on \"Connecting…\", use the noVNC link above"
echo " instead rather than troubleshooting the native client.)"
echo ""
echo " Hotkey is ${CBM_HOTKEY} (override with -e CBM_HOTKEY=...; not the"
echo " project default Cmd+Shift+V — see this script's comment for why)."
echo "======================================================================"
echo ""

cd /app
exec ./build/clipboard-manager -d --foreground
