#include "PrivilegeEscalator.h"
#include "Logging.h"
#include "backend/PlatformInfo.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

namespace util {

// SECURITY: this is the allowlist for env vars forwarded to a privileged
// child. See PrivilegeEscalator.h::envAllowlist() docstring for the full
// rationale. If a user-visible glitch turns out to be caused by a missing
// env var, add it here AND audit it for whether an attacker could
// weaponise it.
QSet<QByteArray> PrivilegeEscalator::envAllowlist()
{
    static const QSet<QByteArray> kAllow = {
        // Display server / windowing
        "DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY",
        "XDG_SESSION_TYPE", "XDG_RUNTIME_DIR",
        // Session DBus (per-user; root child uses it for tray / notifications)
        "DBUS_SESSION_BUS_ADDRESS",
        // Locale
        "LANG", "LANGUAGE",
        "LC_ALL", "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE",
        "LC_MONETARY", "LC_MESSAGES", "LC_PAPER", "LC_NAME", "LC_ADDRESS",
        "LC_TELEPHONE", "LC_MEASUREMENT", "LC_IDENTIFICATION",
        "QT_SCALE_FACTOR", "QT_AUTO_SCREEN_SCALE_FACTOR",
        // Not HOME, XDG_CONFIG_HOME, XDG_CURRENT_DESKTOP, QT_QPA_PLATFORMTHEME
        // or QT_STYLE_OVERRIDE: with them, Qt loads desktop integration (GTK,
        // style engines) that takes the names of further libraries to load from
        // the user's configuration. The child gets root's home, and the path of
        // our own settings file in QIFTOP_SETTINGS_FILE.
    };
    return kAllow;
}

QProcessEnvironment PrivilegeEscalator::filterEnv(const QProcessEnvironment &in)
{
    QProcessEnvironment out;
    const auto allow = envAllowlist();
    const auto keys = in.keys();
    for (const QString &k : keys) {
        if (!allow.contains(k.toLocal8Bit())) continue;
        const QString v = in.value(k);
        if (v.isEmpty()) continue;
        out.insert(k, v);
    }
    return out;
}

// Returns env vars to forward to the privileged child, formatted as
// "KEY=VALUE" lines for `env`-style argv injection (see runPkexec).
QStringList PrivilegeEscalator::sessionEnv()
{
    const QProcessEnvironment filtered =
        filterEnv(QProcessEnvironment::systemEnvironment());
    QStringList out;
    // Where X looks without XAUTHORITY; the child's home is another one.
    const QString cookies = QDir::homePath() + QStringLiteral("/.Xauthority");
    if (!filtered.contains(QStringLiteral("XAUTHORITY")) && QFileInfo::exists(cookies))
        out << QStringLiteral("XAUTHORITY=%1").arg(cookies);
    const auto keys = filtered.keys();
    for (const QString &k : keys)
        out << QStringLiteral("%1=%2").arg(k, filtered.value(k));
    // Force a safe PATH for the root child. Never forward the user's PATH:
    // any later QProcess / QStandardPaths::findExecutable in the privileged
    // process would resolve through user-controlled directories first
    // (LPE primitive). This overrides whatever PATH pkexec / sudo would
    // default to, which historically has varied between distros.
    out << QStringLiteral("PATH=%1")
               .arg(helperSearchPaths().join(QLatin1Char(':')));
    out << QStringLiteral("HOME=%1").arg(qiftop::platform::rootHome());
    out << QStringLiteral("QIFTOP_SETTINGS_FILE=%1").arg(QSettings().fileName());
    // The handoff socket path is added explicitly. The auth nonce is NOT
    // passed on argv (would be world-readable via /proc/<pid>/cmdline) —
    // it lives in a 0600 file whose path is given via QIFTOP_HANDOFF_NONCE_FILE.
    const QString handoff = qEnvironmentVariable("QIFTOP_HANDOFF_SOCKET");
    if (!handoff.isEmpty())
        out << QStringLiteral("QIFTOP_HANDOFF_SOCKET=%1").arg(handoff);
    const QString handoffNonceFile = qEnvironmentVariable("QIFTOP_HANDOFF_NONCE_FILE");
    if (!handoffNonceFile.isEmpty())
        out << QStringLiteral("QIFTOP_HANDOFF_NONCE_FILE=%1").arg(handoffNonceFile);
    return out;
}

namespace {

// Helpers drop or replace the environment, so what the child needs (display,
// handoff socket, ...) goes through `env`, for every helper alike; `-i` because
// some keep more of the user's environment than we want to have in there.
QStringList withSessionEnv(const QString &program, const QStringList &args)
{
    return QStringList{QStringLiteral("env"), QStringLiteral("-i")} << PrivilegeEscalator::sessionEnv() << program << args;
}

// Build a QProcessEnvironment containing only the allowlisted variables, and
// what helpers that run as the user need to look right and find their settings.
// Used to scrub the env of helpers (kdesu, gksudo, lxqt-sudo, beesu,
// x-terminal-emulator+sudo) that inherit the parent's QProcess env by
// default — sudo's `env_reset` saves us in some cases but several of these
// helpers don't go through sudo, and even sudo's defaults can be relaxed
// site-locally.
QProcessEnvironment scrubbedHelperEnv()
{
    const auto own = QProcessEnvironment::systemEnvironment();
    auto env = PrivilegeEscalator::filterEnv(own);
    for (const char *name : {"HOME", "XDG_CURRENT_DESKTOP"})
        if (const QString key = QString::fromLatin1(name); own.contains(key))
            env.insert(key, own.value(key));
    // Same PATH-hardening rationale as sessionEnv(): never let a
    // user-controlled PATH steer our QProcess child to a fake pkexec / sudo.
    env.insert(QStringLiteral("PATH"),
               PrivilegeEscalator::helperSearchPaths().join(QLatin1Char(':')));
    return env;
}

// Start a helper as a regular QProcess (NOT detached). The QProcess is
// parented to QCoreApplication so it outlives the (possibly stack-local)
// escalator object — that's what keeps pkexec / polkit happy: they verify
// their caller (this app) is still alive when presenting the auth dialog.
// The caller is responsible for keeping the app running until the user
// dismisses the old instance (or for our IPC handoff to trigger quit).
bool launchAttached(const QString &program,
                    const QStringList &args,
                    bool verbose,
                    const std::function<void(int)> &onExit)
{
    auto *p = new QProcess(QCoreApplication::instance());
    p->setProcessChannelMode(QProcess::ForwardedChannels);
    // SECURITY: scrub the helper's own env. Several helpers (kdesu, gksudo,
    // lxqt-sudo, beesu, x-terminal-emulator) inherit our environment by
    // default and forward it to the privileged child. Strip everything not
    // on the allowlist; pkexec re-builds via `env` argv (see runPkexec) and
    // therefore depends only on sessionEnv() — which is also allowlist-only.
    p->setProcessEnvironment(scrubbedHelperEnv());
    if (verbose)
        qCInfo(lcVerbose).noquote() << "exec:" << program << args;
    p->start(program, args);
    if (!p->waitForStarted(3000)) {
        if (verbose)
            qCWarning(lcVerbose).noquote() << "  failed to start:" << p->errorString();
        p->deleteLater();
        return false;
    }
    // ~QProcess() kills the child and waits for it, 30 seconds if it is root's
    // and doesn't care.
    QObject::connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, p,
                     [p, program] {
                         // Closes an open prompt. Once past it, pkexec is root's
                         // and unaffected; the other helpers remain the user's,
                         // and would take the new window with them.
                         if (program.endsWith(QLatin1String("/pkexec")))
                             p->terminate();
                         p->setParent(nullptr);
                     });
    QObject::connect(p, &QProcess::finished, p, [p, verbose, onExit](int code, QProcess::ExitStatus st) {
        if (verbose)
            qCInfo(lcVerbose) << "helper exited code=" << code << "status=" << int(st);
        if (onExit)
            onExit(st == QProcess::NormalExit ? code : -1);
        p->deleteLater();
    });
    return true;
}

} // namespace

QStringList PrivilegeEscalator::helperSearchPaths()
{
    // Must stay in lock-step with the PATH forced into the privileged
    // child (sessionEnv() / scrubbedHelperEnv() above).
    return {QStringLiteral("/usr/sbin"), QStringLiteral("/usr/bin"),
            QStringLiteral("/sbin"), QStringLiteral("/bin"),
#if defined(Q_OS_BSD4) && !defined(Q_OS_DARWIN)
            // Where packages go; only root can write there.
            QStringLiteral("/usr/pkg/sbin"), QStringLiteral("/usr/pkg/bin"),
            QStringLiteral("/usr/local/sbin"), QStringLiteral("/usr/local/bin"),
#endif
    };
}

QString PrivilegeEscalator::findHelper(const QString &name)
{
    // SECURITY: pass an explicit search-path list so the lookup ignores
    // the user-controlled $PATH. Otherwise a hostile PATH containing a
    // fake `pkexec` / `sudo` would have qiftop launch the attacker's
    // binary and present it as the authentication helper (credential
    // phishing / privesc). See the docstring in PrivilegeEscalator.h.
    return QStandardPaths::findExecutable(name, helperSearchPaths());
}

PrivilegeEscalator::PrivilegeEscalator(QObject *parent)
    : QObject(parent)
{}

QStringList PrivilegeEscalator::desktopTokens() const
{
    // XDG_CURRENT_DESKTOP can be colon-separated (e.g. "ubuntu:GNOME").
    return qEnvironmentVariable("XDG_CURRENT_DESKTOP")
        .split(QLatin1Char(':'), Qt::SkipEmptyParts);
}

DesktopEnv PrivilegeEscalator::detectDesktop() const
{
    const QStringList tokens = desktopTokens();
    for (const QString &raw : tokens) {
        const QString t = raw.toUpper();
        if (t.contains(QLatin1String("KDE")))      return DesktopEnv::KDE;
        if (t.contains(QLatin1String("GNOME")))    return DesktopEnv::GNOME;
        if (t.contains(QLatin1String("XFCE")))     return DesktopEnv::XFCE;
        if (t.contains(QLatin1String("MATE")))     return DesktopEnv::MATE;
        if (t.contains(QLatin1String("CINNAMON"))) return DesktopEnv::Cinnamon;
        if (t.contains(QLatin1String("LXQT")))     return DesktopEnv::LXQt;
    }
    if (!tokens.isEmpty()) return DesktopEnv::Other;
    return DesktopEnv::Unknown;
}

QList<PrivilegeEscalator::Strategy> PrivilegeEscalator::orderedStrategies() const
{
    // All strategies we know about; one entry per helper. Order within this
    // initialiser is the "natural" preference; orderedStrategies() then
    // re-sorts so the DE-preferred helpers come first.
    const Strategy pkexec  {"pkexec",       [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runPkexec(p, a); }};
    const Strategy kdesu   {"kdesu",        [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runKdesu(p, a); }};
    const Strategy gksu    {"gksudo",       [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runGksu("gksudo", p, a); }};
    const Strategy lxqtSu  {"lxqt-sudo",    [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runGksu("lxqt-sudo", p, a); }};
    const Strategy beesu   {"beesu",        [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runGksu("beesu", p, a); }};
    const Strategy termSu  {"x-terminal+sudo", [](PrivilegeEscalator *e, const QString &p, const QStringList &a){ return e->runTermSudo(p, a); }};

    QList<Strategy> ordered;
    switch (detectDesktop()) {
    case DesktopEnv::KDE:
        ordered = {kdesu, pkexec, gksu, lxqtSu, beesu, termSu};
        break;
    case DesktopEnv::LXQt:
        ordered = {lxqtSu, pkexec, kdesu, gksu, beesu, termSu};
        break;
    case DesktopEnv::GNOME:
    case DesktopEnv::Cinnamon:
    case DesktopEnv::MATE:
    case DesktopEnv::XFCE:
    case DesktopEnv::Other:
    case DesktopEnv::Unknown:
    default:
        ordered = {pkexec, gksu, kdesu, lxqtSu, beesu, termSu};
        break;
    }
    return ordered;
}

QStringList PrivilegeEscalator::plannedStrategies() const
{
    QStringList out;
    for (const Strategy &s : orderedStrategies())
        out << s.id;
    return out;
}

bool PrivilegeEscalator::relaunch(const QString &program,
                                  const QStringList &args,
                                  QString *usedStrategy)
{
    if (m_verbose) {
        qCInfo(lcVerbose).noquote() << "relaunch: program=" << program
                                    << " args=" << args
                                    << " desktop=" << desktopTokens();
    }
    for (const Strategy &s : orderedStrategies()) {
        emit status(tr("Trying %1…").arg(s.id));
        if (m_verbose)
            qCInfo(lcVerbose).noquote() << "trying strategy:" << s.id;
        if (s.run(this, program, args)) {
            if (usedStrategy) *usedStrategy = s.id;
            emit status(tr("Launched via %1.").arg(s.id));
            return true;
        }
    }
    emit status(tr("No privilege helper succeeded."));
    return false;
}

// ----- individual helpers ---------------------------------------------------

bool PrivilegeEscalator::runPkexec(const QString &program, const QStringList &args)
{
    const QString path = findHelper(QStringLiteral("pkexec"));
    if (path.isEmpty()) return false;

    // pkexec sanitises the environment of the child. To get the GUI to attach
    // to the user's session we re-inject the variables via `env` *after*
    // pkexec, which runs them as root via the standard PATH lookup.
    QStringList cmd;
    cmd << withSessionEnv(program, args);
    return launchAttached(path, cmd, m_verbose, m_onHelperExit);
}

bool PrivilegeEscalator::runKdesu(const QString &program, const QStringList &args)
{
    // kdesu (KDE 5/6 binary is sometimes `kdesu`, sometimes `kdesudo`).
    QString path = findHelper(QStringLiteral("kdesu"));
    if (path.isEmpty()) path = findHelper(QStringLiteral("kdesudo"));
    if (path.isEmpty()) return false;

    QStringList cmd;
    cmd << QStringLiteral("-c");
    // kdesu's -c expects a single shell-quoted command string.
    QStringList parts = withSessionEnv(program, args);
    for (QString &p : parts) p = QStringLiteral("'%1'").arg(p.replace(QLatin1Char('\''), QLatin1String("'\\''")));
    cmd << parts.join(QLatin1Char(' '));
    return launchAttached(path, cmd, m_verbose, m_onHelperExit);
}

bool PrivilegeEscalator::runGksu(const QString &id, const QString &program, const QStringList &args)
{
    const QString path = findHelper(id);
    if (path.isEmpty()) return false;

    QStringList cmd;
    cmd << withSessionEnv(program, args);
    return launchAttached(path, cmd, m_verbose, m_onHelperExit);
}

bool PrivilegeEscalator::runTermSudo(const QString &program, const QStringList &args)
{
    // Last-resort fallback: open a terminal so that the user has somewhere to
    // type their password. Not pretty, but at least it works on any minimal
    // X11/Wayland session that lacks polkit / kdesu / gksudo.
    QString term = findHelper(QStringLiteral("x-terminal-emulator"));
    if (term.isEmpty()) term = findHelper(QStringLiteral("xterm"));
    if (term.isEmpty()) return false;

    const QString sudo = findHelper(QStringLiteral("sudo"));
    if (sudo.isEmpty()) return false;

    QStringList cmd;
    cmd << QStringLiteral("-e") << sudo << withSessionEnv(program, args);
    return launchAttached(term, cmd, m_verbose, m_onHelperExit);
}

} // namespace util
