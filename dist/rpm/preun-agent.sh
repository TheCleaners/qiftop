# RPM %preun scriptlet for qiftop-agent. $1 == 0 on final removal.
# Stops the agent and undoes a `systemctl enable` while the unit still exists.

if [ "$1" = "0" ] && command -v systemctl >/dev/null 2>&1; then
    systemctl --no-reload disable --now qiftop-agent.service >/dev/null 2>&1 || true
fi

exit 0
