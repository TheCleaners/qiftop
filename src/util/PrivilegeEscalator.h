#pragma once

#include <QObject>
#include <QSet>
#include <QStringList>
#include <QProcessEnvironment>

#include <functional>

namespace util {

// Identifiers for the desktop environments we know how to take advantage of
// when picking a privilege-escalation helper. Order is not significant.
enum class DesktopEnv {
    Unknown, KDE, GNOME, XFCE, MATE, Cinnamon, LXQt, Other
};

// Abstracts choosing and invoking a privilege-escalation helper (`pkexec`,
// `kdesu`, `gksudo`, …). The escalator inspects the running desktop session
// and proposes an ordered list of strategies — DE-specific helpers first,
// then progressively more generic ones — and runs them until one starts a
// child process successfully.
//
// The escalator never kills the parent application: helpers like pkexec
// refuse to authenticate if their caller has already exited (manifesting as
// "Refusing to render service to dead parents"). Callers should keep the
// current instance running and let the user close it once the privileged
// copy appears.
class PrivilegeEscalator : public QObject {
    Q_OBJECT

public:
    explicit PrivilegeEscalator(QObject *parent = nullptr);

    void setVerbose(bool v) { m_verbose = v; }

    [[nodiscard]] DesktopEnv  detectDesktop() const;
    [[nodiscard]] QStringList desktopTokens() const;

    // Lists the strategy IDs (`pkexec`, `kdesu`, …) that would be attempted
    // in order for the current environment, after filtering out helpers not
    // installed on the system. Useful for introspection / tests.
    [[nodiscard]] QStringList plannedStrategies() const;

    // Returns the allowlist of environment variable names forwarded to a
    // privileged child. Exposed for tests / auditing.
    //
    // SECURITY: this is an **allowlist**, not a denylist. The privileged
    // child runs as root with `AT_SECURE` unset, so ld.so honours
    // `LD_PRELOAD`, `LD_LIBRARY_PATH`, `LD_AUDIT`, `QT_PLUGIN_PATH`,
    // `GTK_MODULES`, etc., from whatever environment we hand it. A
    // denylist will *always* lose this race against new loader / toolkit
    // knobs; only an allowlist is safe.
    [[nodiscard]] static QSet<QByteArray> envAllowlist();

    // Filters `in` through `envAllowlist()`, returning a new
    // QProcessEnvironment containing only allowlisted keys with their
    // original values. Empty values are skipped.
    [[nodiscard]] static QProcessEnvironment filterEnv(const QProcessEnvironment &in);

    // The child's whole environment, as "KEY=VALUE". Exposed for tests.
    [[nodiscard]] static QStringList sessionEnv();

    // The fixed list of directories searched when resolving a privilege
    // helper binary (pkexec, sudo, kdesu, …). Matches the PATH forced into
    // the privileged child. Exposed for tests / auditing.
    [[nodiscard]] static QStringList helperSearchPaths();

    // Resolves a helper binary name to an absolute path using ONLY
    // helperSearchPaths() — never the caller's $PATH.
    //
    // SECURITY: helpers must NOT be looked up via the user-controlled
    // $PATH that qiftop was launched with. A hostile PATH containing a
    // fake `pkexec` would make qiftop execute the attacker's binary and
    // prompt the user to authenticate to it (credential phishing /
    // privilege escalation). The forced safe PATH applies to the lookup
    // here, exactly as it applies to the child's environment.
    // Exposed for tests.
    [[nodiscard]] static QString findHelper(const QString &name);

    // Tries each strategy in order until one starts a privileged copy of
    // (program, args). Returns true and writes the chosen strategy id into
    // `usedStrategy` on success.
    bool relaunch(const QString &program,
                  const QStringList &args,
                  QString *usedStrategy = nullptr);

    // Called with the helper's exit code when it ends (-1: crashed), possibly
    // long after this object is gone. Non-zero before the child has reported in
    // usually means the user cancelled the password prompt.
    void setOnHelperExit(std::function<void(int)> cb) { m_onHelperExit = std::move(cb); }

signals:
    void status(QString message);

private:
    struct Strategy {
        QString id;
        std::function<bool(PrivilegeEscalator *, const QString &, const QStringList &)> run;
    };

    [[nodiscard]] QList<Strategy> orderedStrategies() const;

    bool runPkexec  (const QString &program, const QStringList &args);
    bool runKdesu   (const QString &program, const QStringList &args);
    bool runGksu    (const QString &id, const QString &program, const QStringList &args);
    bool runTermSudo(const QString &program, const QStringList &args);

    std::function<void(int)> m_onHelperExit;
    bool m_verbose = false;
};

} // namespace util
