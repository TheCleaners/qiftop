# RPM %postun scriptlet for qiftop-agent.
# RPM semantics: $1 == 0 on final removal, $1 >= 1 on upgrade (the new
# version's files are already in place: restart, or the old daemon would keep
# running, unfixed bugs included, until the next reboot).

if [ "$1" = "0" ]; then
    if command -v systemctl >/dev/null 2>&1; then
        systemctl stop qiftop-agent.service >/dev/null 2>&1 || true
        systemctl daemon-reload >/dev/null 2>&1 || true
    fi
elif command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload >/dev/null 2>&1 || true
    systemctl try-restart qiftop-agent.service >/dev/null 2>&1 || true
fi

exit 0
