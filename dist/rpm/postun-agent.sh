# RPM %postun scriptlet for qiftop-agent.
# RPM semantics: $1 == 0 on final removal, $1 >= 1 on upgrade (the restart is
# in the new package's %post).

if [ "$1" = "0" ] && command -v systemctl >/dev/null 2>&1; then
    systemctl stop qiftop-agent.service >/dev/null 2>&1 || true
    systemctl daemon-reload >/dev/null 2>&1 || true
fi

exit 0
