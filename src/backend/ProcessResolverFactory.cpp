#include "ProcessResolverFactory.h"

#include "CompositeResolver.h"
#include "null/NullProcessResolver.h"
#include "util/Logging.h"

// Linux platform headers come in only if the platform backend was selected
// AND at least one of the three attribution features was compiled in.
// Step 2 brings SockDiagResolver (process attribution), step 3 brings
// CgroupClassifier (container attribution); they compose via
// CompositeResolver. Step 4 adds NetnsScanner on top.
#if defined(BACKEND_LINUX) && \
    (defined(QIFTOP_ENABLE_PROCESS_ATTRIBUTION) ||   \
     defined(QIFTOP_ENABLE_CONTAINER_ATTRIBUTION) || \
     defined(QIFTOP_ENABLE_NETNS_SCAN))
#  define QIFTOP_HAS_LINUX_ATTRIBUTION 1
#endif

#ifdef QIFTOP_HAS_LINUX_ATTRIBUTION
#  ifdef QIFTOP_ENABLE_PROCESS_ATTRIBUTION
#    include "linux/SockDiagResolver.h"
#  endif
#  ifdef QIFTOP_ENABLE_CONTAINER_ATTRIBUTION
#    include "linux/CgroupClassifier.h"
#  endif
#  ifdef QIFTOP_ENABLE_NETNS_SCAN
#    include "linux/NetnsScanner.h"
#  endif
#  ifdef QIFTOP_HAVE_BPF
#    include "linux/BpfBirthSource.h"
#    include <unistd.h>
#  endif
#endif

namespace qiftop::backend {

std::unique_ptr<ProcessResolver>
createProcessResolver(const ProcessResolverConfig &cfg)
{
    const bool attributionOff =
        cfg.eagerness == AttributionEagerness::Off
        || (!cfg.processAttribution && !cfg.containerAttribution && !cfg.netnsScan);
    if (attributionOff) {
        qCInfo(lcVerbose) << "ProcessResolverFactory: attribution disabled by config; "
                              "using Null resolver";
        auto resolver = std::make_unique<NullProcessResolver>();
        resolver->initialize();
        return resolver;
    }

#ifdef QIFTOP_HAS_LINUX_ATTRIBUTION
    auto composite = std::make_unique<CompositeResolver>();
#  ifdef QIFTOP_HAVE_BPF
    // eBPF socket-birth goes FIRST (except for TCP, see isFallbackFor()): it captures the owning pid at connect()/
    // accept() time, recovering short-lived processes that sock_diag misses
    // because they've already exited by the periodic dump. Skip-safe — if the
    // program can't load/attach (no BTF / trampolines / CAP_BPF) the source's
    // initialize() returns false and we just don't add it (conntrack-only).
    if (cfg.processAttribution) {
        auto r = std::make_unique<linuximpl::BpfBirthSource>(cfg.containerAttribution);
        if (r->initialize()) {
            qCInfo(lcVerbose) << "ProcessResolverFactory: BpfBirthSource added (eBPF birth, first)";
            composite->add(std::move(r));
        } else {
            // Everything still works, just worse, so say why once — but not to
            // unprivileged frontends, where it is expected.
            const QString msg = QStringLiteral(
                "eBPF birth attribution is off: %1. Connections of short-lived "
                "processes may show no process.").arg(r->failureReason());
            if (::geteuid() == 0)
                qWarning().noquote() << msg;
            else
                qCInfo(lcVerbose).noquote() << msg;
        }
    }
#  endif
#  ifdef QIFTOP_ENABLE_PROCESS_ATTRIBUTION
    if (cfg.processAttribution) {
        auto r = std::make_unique<linuximpl::SockDiagResolver>(cfg.tuning);
        if (r->initialize()) {
            qCInfo(lcVerbose) << "ProcessResolverFactory: SockDiagResolver added";
            composite->add(std::move(r));
        } else {
            qCInfo(lcVerbose) << "ProcessResolverFactory: SockDiagResolver probe failed";
        }
    }
#  endif
#  ifdef QIFTOP_ENABLE_CONTAINER_ATTRIBUTION
    if (cfg.processAttribution && cfg.containerAttribution) {
        auto r = std::make_unique<linuximpl::CgroupClassifier>(cfg.tuning);
        if (r->initialize()) {
            qCInfo(lcVerbose) << "ProcessResolverFactory: CgroupClassifier added";
            composite->add(std::move(r));
        } else {
            qCInfo(lcVerbose) << "ProcessResolverFactory: CgroupClassifier probe failed";
        }
    }
#  endif
#  ifdef QIFTOP_ENABLE_NETNS_SCAN
    if (cfg.processAttribution && cfg.netnsScan) {
        auto r = std::make_unique<linuximpl::NetnsScanner>(cfg.tuning);
        if (r->initialize()) {
            qCInfo(lcVerbose) << "ProcessResolverFactory: NetnsScanner added";
            composite->add(std::move(r));
        } else {
            qCInfo(lcVerbose) << "ProcessResolverFactory: NetnsScanner probe failed";
        }
    }
#  endif
    if (!composite->capabilities().isEmpty()) {
        qCInfo(lcVerbose) << "ProcessResolverFactory: composite caps="
                          << composite->capabilities();
        return composite;
    }
    qCInfo(lcVerbose) << "ProcessResolverFactory: every layer disabled or probe-failed; "
                         "degrading to Null";
    (void)cfg;
#else
    (void)cfg;
    qCInfo(lcVerbose) << "ProcessResolverFactory: no attribution backend "
                         "compiled in for this platform — using Null resolver";
#endif

    auto resolver = std::make_unique<NullProcessResolver>();
    resolver->initialize();
    return resolver;
}

} // namespace qiftop::backend
