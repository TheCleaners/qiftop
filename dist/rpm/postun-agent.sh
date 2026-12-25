# RPM %postun scriptlet for qiftop-agent. The restart on upgrade is in the new
# package's %post, stopping on removal in %preun.

if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload >/dev/null 2>&1 || true
fi

exit 0
