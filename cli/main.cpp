#include "memory_pressure/runtime.h"
#include "memory_pressure/serialize.h"
#include "memory_pressure/version.h"
#include "memory_pressure/providers/cuda.h"
#include "memory_pressure/providers/storage.h"
#include "memory_pressure/providers/synthetic.h"
#include "memory_pressure/providers/windows.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace memory_pressure;

namespace {

constexpr std::uint64_t kGiB = 1024ULL * 1024 * 1024;

// The command line is wrong: exit code 2.  Every other failure exits with 1.
struct UsageError : std::runtime_error { using std::runtime_error::runtime_error; };

std::string human_bytes(std::uint64_t b) {
    const double u = static_cast<double>(b);
    if (u >= 1024.0*1024.0*1024.0) return std::to_string(u/(1024.0*1024.0*1024.0)) + " GiB";
    if (u >= 1024.0*1024.0) return std::to_string(u/(1024.0*1024.0)) + " MiB";
    if (u >= 1024.0) return std::to_string(u/1024.0) + " KiB";
    return std::to_string(b) + " B";
}

void print_usage(std::ostream& out) {
    out << "memory-pressure - Memory Pressure " << version_string() << "\n"
           "usage: memory-pressure <command> [options]\n"
           "commands:\n"
           "  info                    show version and detected platform/capabilities\n"
           "  observe                 sample providers and print raw observations\n"
           "  domains                 refresh and list pressure domains\n"
           "  status [--json]         refresh and print current pressure status\n"
           "  snapshot [--json]       refresh and print the latest snapshot\n"
           "  watch [--steps N] [--interval-ms M]  bounded periodic refresh display\n"
           "  budget --domain <id> --hard B [--soft B] [--emergency B]\n"
           "                          show a domain as it would be under a budget\n"
           "  policy                  show the active policy\n"
           "  pressure                show pressure levels\n"
           "  admit --domain <id> --bytes B  show an admission hint\n"
           "  explain --domain <id>   show a structured explanation\n"
           "  simulate [--scenario <name>] [--steps N]  run a synthetic scenario\n"
           "  events [--json]         collect and print events from a refresh\n"
           "  stats [--json]          show runtime telemetry\n"
           "  selftest                run built-in self-checks\n"
           "  benchmark               run micro-benchmarks\n"
           "  help, version           show this text, or the version\n"
           "B is a number of bytes, or a number with KiB, MiB, GiB or TiB: 8GiB\n"
           "exit codes: 0 success, 1 failure, 2 wrong command line\n";
}

std::uint64_t parse_number(const std::string& option, std::string_view text) {
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
    if (text.empty() || ec != std::errc() || end != text.data() + text.size())
        throw UsageError(option + " needs a whole number, not '" + std::string(text) + "'");
    return v;
}

std::uint64_t parse_bytes(const std::string& option, const std::string& text) {
    static const std::pair<std::string_view, int> units[] = {{"KiB", 10}, {"MiB", 20}, {"GiB", 30}, {"TiB", 40}};
    for (const auto& [unit, shift] : units) {
        if (!text.ends_with(unit)) continue;
        const std::uint64_t n = parse_number(option, std::string_view(text).substr(0, text.size() - unit.size()));
        if (n > (~std::uint64_t{0} >> shift)) throw UsageError(option + " is too large: '" + text + "'");
        return n << shift;
    }
    return parse_number(option, text);
}

// The options of one command.  Anything the command does not know is an error.
class Options {
public:
    Options(int argc, char** argv, const std::vector<std::string>& flags, const std::vector<std::string>& valued) {
        const std::string cmd = argv[1];
        for (int i = 2; i < argc; ++i) {
            const std::string a = argv[i];
            const bool flag = std::find(flags.begin(), flags.end(), a) != flags.end();
            if (!flag && std::find(valued.begin(), valued.end(), a) == valued.end())
                throw UsageError("unknown argument '" + a + "' for " + cmd);
            if (!flag && (i + 1 >= argc || std::string_view(argv[i + 1]).starts_with("--")))
                throw UsageError(a + " needs a value");
            if (!values_.emplace(a, flag ? "" : argv[++i]).second) throw UsageError(a + " is given twice");
        }
    }
    bool has(const std::string& name) const { return values_.contains(name); }
    const std::string& need(const std::string& name) const {
        const auto it = values_.find(name);
        if (it == values_.end()) throw UsageError(name + " is required");
        return it->second;
    }
    std::uint64_t number(const std::string& name, std::uint64_t fallback) const {
        return has(name) ? parse_number(name, need(name)) : fallback;
    }
    PressureDomainId domain() const {
        const auto id = PressureDomainId::from_hex(need("--domain"));
        if (!id) throw UsageError("--domain needs an id of 32 hexadecimal digits, as 'domains' prints it");
        return *id;
    }

private:
    std::map<std::string, std::string> values_;
};

void print_domain_state(const DomainState& d) {
    std::cout << d.id.to_hex() << " " << to_string(d.type) << " level=" << to_string(d.level)
              << " prev=" << to_string(d.previous_level) << " util=" << d.utilization
              << " avail=" << human_bytes(d.available) << " score=" << d.score
              << " trend=" << to_string(d.trend) << " ts=" << d.timestamp_ms << "\n";
}

void register_providers(PressureRuntime& rt) {
    rt.register_provider(std::make_shared<WindowsHostProvider>());
    rt.register_provider(std::make_shared<CudaDeviceProvider>());
    rt.register_provider(std::make_shared<StorageProvider>(".", DomainType::PersistentStorageCapacity));
}

std::shared_ptr<const Snapshot> refresh_now(PressureRuntime& rt) {
    return rt.refresh(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count()));
}

// A level counts only once several samples in a row confirm it, so a single
// refresh shows every domain as NORMAL.  This samples until the levels are
// confirmed; a value that keeps crossing a threshold ends it after 8 samples.
std::shared_ptr<const Snapshot> refresh_settled(PressureRuntime& rt) {
    auto snap = refresh_now(rt);
    auto held = [&] { return std::any_of(snap->domains.begin(), snap->domains.end(), [](const DomainState& d) { return d.in_hysteresis_hold; }); };
    for (int i = 1; i < 8 && held(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        snap = refresh_now(rt);
    }
    return snap;
}

const DomainState& need_domain(const Snapshot& snap, const PressureDomainId& id) {
    const DomainState* d = snap.find_domain(id);
    if (!d) throw std::runtime_error("no domain " + id.to_hex() + "; 'domains' lists them");
    return *d;
}

SyntheticDomainSpec synthetic(std::uint64_t n, DomainType type, const char* group, std::uint64_t capacity, double phase = 0.0) {
    SyntheticDomainSpec d;
    d.id = PressureDomainId{1, n};
    d.type = type;
    d.group = group;
    d.total_capacity = capacity;
    d.phase = phase;
    return d;
}

SyntheticScenario parse_scenario(const std::string& name) {
    std::string known;
    for (int i = 0; i < static_cast<int>(SyntheticScenario::Custom); ++i) {
        const auto s = static_cast<SyntheticScenario>(i);
        if (name == to_string(s)) return s;
        known += std::string(known.empty() ? "" : ", ") + to_string(s);
    }
    throw UsageError("unknown scenario '" + name + "'; known are " + known);
}

int cmd_info() {
    std::cout << "Memory Pressure " << version_string() << "\n";
#ifdef _WIN32
    std::cout << "Platform: Windows (native)\n";
#else
    std::cout << "Platform: no host memory provider for this system\n";
#endif
    WindowsHostProvider host;
    const auto h = host.sample(0);
    if (h.status != ProviderStatus::Healthy) std::cout << "Host: " << to_string(h.status) << " " << h.error << "\n";
    for (const auto& o : h.observations)
        std::cout << "  " << to_string(o.type) << ": total=" << human_bytes(o.total_capacity)
                  << " committed=" << human_bytes(o.committed) << " available=" << human_bytes(o.available)
                  << " provenance=" << to_string(o.provenance) << "\n";
    CudaDeviceProvider cuda;
    std::cout << "CUDA: " << (cuda.supported() ? "supported" : "not supported")
              << " devices=" << cuda.device_count() << "\n";
    if (cuda.supported()) {
        for (const auto& o : cuda.sample(0).observations) {
            std::cout << "  " << to_string(o.type) << " (" << o.native_resource_id << "): ";
            if (o.validity == Validity::Valid)
                std::cout << "total=" << human_bytes(o.total_capacity) << " free=" << human_bytes(o.available);
            else
                std::cout << to_string(o.validity) << " " << o.detail;
            std::cout << " provenance=" << to_string(o.provenance) << "\n";
        }
    }
    return 0;
}

int cmd_simulate(const Options& opt) {
    const SyntheticScenario sc = opt.has("--scenario") ? parse_scenario(opt.need("--scenario")) : SyntheticScenario::GradualGrowth;
    const std::uint64_t steps = opt.number("--steps", 60);

    // The domains the scenario acts on.
    struct Row { std::string label; SyntheticDomainSpec spec; };
    std::vector<Row> rows;
    if (sc == SyntheticScenario::MultiGpu) {
        for (std::uint64_t i = 0; i < 4; ++i)
            rows.push_back({"gpu" + std::to_string(i), synthetic(i + 1, DomainType::AcceleratorMemory, "gpu", 32 * kGiB, static_cast<double>(i))});
    } else if (sc == SyntheticScenario::OneRecovering) {
        rows.push_back({"gpu0", synthetic(1, DomainType::AcceleratorMemory, "gpu0", 32 * kGiB)});
        rows.push_back({"gpu1", synthetic(2, DomainType::AcceleratorMemory, "gpu1", 32 * kGiB)});
    } else {
        rows.push_back({"gpu", synthetic(1, DomainType::AcceleratorMemory, "gpu", 32 * kGiB)});
    }
    rows.push_back({"host", synthetic(10, DomainType::HostMemory, "host", 64 * kGiB)});
    if (sc == SyntheticScenario::PinnedExhaustion)
        rows.push_back({"pinned", synthetic(11, DomainType::PinnedHostMemory, "pinned", 32 * kGiB)});
    if (sc == SyntheticScenario::PersistentTier)
        rows.push_back({"persistent", synthetic(12, DomainType::PersistentStorageCapacity, "persistent", 32 * kGiB)});

    PressureRuntime rt;
    std::vector<SyntheticDomainSpec> specs;
    for (const auto& row : rows) {
        specs.push_back(row.spec);
        Budget b;
        b.hard_capacity = row.spec.total_capacity;
        b.emergency_reserve_bytes = row.spec.total_capacity / 16;
        if (const auto err = rt.set_budget(row.spec.id, b)) throw std::runtime_error("invalid budget: " + *err);
    }
    rt.register_provider(std::make_shared<SyntheticProvider>(std::move(specs), sc, 100, 4));

    std::map<std::string, PressureLevel> last;
    for (std::uint64_t i = 0; i < steps; ++i) {
        const auto snap = rt.refresh(1000 + i * 100);
        bool transition = false;
        std::cout << "step=" << i << " gen=" << snap->generation << " aggregate=" << to_string(snap->aggregate_level);
        for (const auto& row : rows) {
            const DomainState* d = snap->find_domain(row.spec.id);
            const PressureLevel level = d ? d->level : PressureLevel::Unknown;
            std::cout << " " << row.label << "=" << to_string(level) << " util=" << (d ? d->utilization : 0.0);
            if (d && d->validity == Validity::Stale) std::cout << " (stale)";
            const auto [it, first] = last.emplace(row.label, level);
            if (!first && it->second != level) transition = true;
            it->second = level;
        }
        std::cout << (transition ? "  [transition]\n" : "\n");
    }
    return 0;
}

int cmd_selftest() {
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        std::cout << (ok ? "ok    " : "FAIL  ") << what << "\n";
        if (!ok) ++failed;
    };
    check(!validate_policy(default_policy()), "the default policy is valid");
    PressureRuntime rt;
    const SyntheticDomainSpec gpu = synthetic(1, DomainType::AcceleratorMemory, "gpu", 8 * kGiB);
    rt.register_provider(std::make_shared<SyntheticProvider>(std::vector<SyntheticDomainSpec>{gpu}, SyntheticScenario::GradualGrowth, 100, 4));
    Budget b;
    b.hard_capacity = 4 * kGiB;
    b.emergency_reserve_bytes = kGiB / 2;
    check(!rt.set_budget(gpu.id, b), "a budget is accepted");
    std::uint64_t now = 1000;
    rt.refresh(now);
    check(rt.admit(gpu.id, 1024).decision == AdmissionDecision::Accept, "work is admitted at the start");
    for (int i = 0; i < 30; ++i) rt.refresh(now += 100);
    const auto snap = rt.current_snapshot();
    const DomainState* d = snap->find_domain(gpu.id);
    check(d && d->level == PressureLevel::Exhausted, "growth past the budget is EXHAUSTED");
    check(rt.admit(gpu.id, 1024).decision == AdmissionDecision::Reject, "work is rejected then");
    const std::string text = json_dump(snapshot_to_json(*snap));
    const auto parsed = json_parse(text);
    const auto back = parsed ? snapshot_from_json(*parsed) : std::nullopt;
    check(back && json_dump(snapshot_to_json(*back)) == text, "a snapshot reads back as it was written");
    std::cout << "selftest " << (failed == 0 ? "PASS" : "FAIL") << "\n";
    return failed == 0 ? 0 : 1;
}

int cmd_benchmark() {
    PressureRuntime rt;
    std::vector<SyntheticDomainSpec> ds;
    for (std::uint64_t i = 0; i < 64; ++i)
        ds.push_back(synthetic(i + 1, DomainType::AcceleratorMemory, "gpu", 8 * kGiB, static_cast<double>(i) / 64.0));
    rt.register_provider(std::make_shared<SyntheticProvider>(std::move(ds), SyntheticScenario::GradualGrowth, 100, 4));
    for (std::uint64_t i = 0; i < 5; ++i) rt.refresh(1000 + i * 100);
    const int N = 200;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; ++i) rt.refresh(10000 + static_cast<std::uint64_t>(i) * 100);
    const auto t1 = std::chrono::steady_clock::now();
    const double us = std::chrono::duration<double, std::micro>(t1 - t0).count() / N;
    std::cout << "refresh (64 domains): " << us << " us/snapshot\n";
    return 0;
}

int run(int argc, char** argv) {
    if (argc < 2) { print_usage(std::cout); return 0; }
    const std::string cmd = argv[1];
    auto options = [&](const std::vector<std::string>& flags, const std::vector<std::string>& valued) {
        return Options(argc, argv, flags, valued);
    };

    if (cmd == "help" || cmd == "--help" || cmd == "-h") { options({}, {}); print_usage(std::cout); return 0; }
    if (cmd == "version" || cmd == "--version") { options({}, {}); std::cout << version_string() << "\n"; return 0; }
    if (cmd == "info") { options({}, {}); return cmd_info(); }
    if (cmd == "simulate") return cmd_simulate(options({}, {"--scenario", "--steps"}));
    if (cmd == "selftest") { options({}, {}); return cmd_selftest(); }
    if (cmd == "benchmark") { options({}, {}); return cmd_benchmark(); }

    PressureRuntime rt;
    if (cmd == "policy") {
        options({}, {});
        const auto p = rt.current_policy();
        std::cout << "policy version=" << p->version << " name=" << p->name << " revision=" << p->revision() << "\n"
                  << json_dump(policy_to_json(*p)) << "\n";
        return 0;
    }

    if (cmd == "observe") {
        options({}, {});
        register_providers(rt);
        const auto snap = refresh_now(rt);
        for (const auto& d : snap->domains) {
            std::cout << d.id.to_hex() << " " << to_string(d.type) << " provider=" << d.provider
                      << " total=" << human_bytes(d.total_capacity) << " committed=" << human_bytes(d.committed)
                      << " available=" << human_bytes(d.available) << " conf=" << to_string(d.confidence)
                      << " prov=" << to_string(d.provenance) << " validity=" << to_string(d.validity) << "\n";
        }
        for (const auto& w : snap->warnings) std::cout << "warning: " << w << "\n";
        return 0;
    }

    if (cmd == "domains" || cmd == "pressure") {
        options({}, {});
        register_providers(rt);
        for (const auto& d : refresh_settled(rt)->domains) print_domain_state(d);
        return 0;
    }

    if (cmd == "status" || cmd == "snapshot") {
        const Options opt = options({"--json"}, {});
        register_providers(rt);
        const auto snap = refresh_settled(rt);
        if (opt.has("--json")) { std::cout << json_dump(snapshot_to_json(*snap)) << "\n"; return 0; }
        std::cout << "aggregate=" << to_string(snap->aggregate_level) << " score=" << snap->aggregate_score
                  << " generation=" << snap->generation << " policy=" << snap->policy_name
                  << " domains=" << snap->domains.size() << "\n";
        for (const auto& d : snap->domains) print_domain_state(d);
        return 0;
    }

    if (cmd == "watch") {
        const Options opt = options({}, {"--steps", "--interval-ms"});
        const std::uint64_t steps = opt.number("--steps", 10);
        const std::uint64_t interval_ms = opt.number("--interval-ms", 200);
        if (interval_ms > 24ULL * 60 * 60 * 1000) throw UsageError("--interval-ms may be at most one day");
        register_providers(rt);
        for (std::uint64_t i = 0; i < steps; ++i) {
            if (i != 0) std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
            const auto snap = refresh_now(rt);
            std::cout << "[" << i << "] aggregate=" << to_string(snap->aggregate_level)
                      << " gen=" << snap->generation << "\n";
            for (const auto& d : snap->domains)
                std::cout << "  " << d.id.to_hex() << " " << to_string(d.type) << " util=" << d.utilization
                          << " level=" << to_string(d.level) << "\n";
            std::cout.flush();
        }
        return 0;
    }

    if (cmd == "budget") {
        const Options opt = options({}, {"--domain", "--hard", "--soft", "--emergency"});
        const PressureDomainId id = opt.domain();
        Budget b;
        b.hard_capacity = parse_bytes("--hard", opt.need("--hard"));
        if (opt.has("--soft")) b.soft_capacity = parse_bytes("--soft", opt.need("--soft"));
        if (opt.has("--emergency")) b.emergency_reserve_bytes = parse_bytes("--emergency", opt.need("--emergency"));
        if (b.hard_capacity == 0) throw UsageError("--hard must be more than 0");
        if (const auto err = rt.set_budget(id, b)) throw UsageError("invalid budget: " + *err);
        register_providers(rt);
        const auto snap = refresh_settled(rt);
        const DomainState& d = need_domain(*snap, id);
        std::cout << "budget for " << id.to_hex() << " hard=" << human_bytes(b.hard_capacity)
                  << " usable=" << human_bytes(d.usable_capacity) << " (for this run only)\n";
        print_domain_state(d);
        std::cout << d.explanation << "\n";
        return 0;
    }

    if (cmd == "admit") {
        const Options opt = options({}, {"--domain", "--bytes"});
        const PressureDomainId id = opt.domain();
        const std::uint64_t bytes = parse_bytes("--bytes", opt.need("--bytes"));
        register_providers(rt);
        need_domain(*refresh_settled(rt), id);
        const auto hint = rt.admit(id, bytes);
        std::cout << "admit(" << id.to_hex() << ", " << human_bytes(bytes) << ") = " << to_string(hint.decision)
                  << "\n  " << hint.explanation << "\n";
        return 0;
    }

    if (cmd == "explain") {
        const PressureDomainId id = options({}, {"--domain"}).domain();
        register_providers(rt);
        need_domain(*refresh_settled(rt), id);
        std::cout << rt.explain(id) << "\n";
        return 0;
    }

    if (cmd == "events") {
        const bool as_json = options({"--json"}, {}).has("--json");
        register_providers(rt);
        const auto sub = rt.subscribe(SubscriptionFilter{});
        refresh_settled(rt);
        PressureEvent e;
        int n = 0;
        for (; sub->try_pop(e); ++n) {
            if (as_json) std::cout << json_dump(event_to_json(e)) << "\n";
            else std::cout << to_string(e.type) << " gen=" << e.generation << " domain="
                           << (e.domain ? e.domain->to_hex() : "") << " detail=" << e.detail << "\n";
        }
        if (!as_json) std::cout << "events=" << n << "\n";
        return 0;
    }

    if (cmd == "stats") {
        const bool as_json = options({"--json"}, {}).has("--json");
        register_providers(rt);
        refresh_settled(rt);
        const RuntimeStats s = rt.stats();
        if (as_json) std::cout << json_dump(stats_to_json(s)) << "\n";
        else std::cout << "snapshots=" << s.snapshots << " observations=" << s.observations
                       << " transitions=" << s.pressure_transitions
                       << " refresh_latency_us=" << s.refresh_latency_us << "\n";
        return 0;
    }

    throw UsageError("unknown command '" + cmd + "'");
}

} // anonymous namespace

int main(int argc, char** argv) {
    try {
        const int code = run(argc, argv);
        std::cout.flush();
        if (!std::cout) { std::cerr << "error: cannot write the output\n"; return 1; }
        return code;
    } catch (const UsageError& e) {
        std::cerr << "error: " << e.what() << "\n'memory-pressure help' shows the commands\n";
        return 2;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
