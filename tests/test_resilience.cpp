// Regression cases for the runtime, the JSON layer, subscriptions and the
// providers.  Run one with: memory_pressure_tests <name>
#include "test_harness.h"
#include "memory_pressure/hysteresis.h"
#include "memory_pressure/runtime.h"
#include "memory_pressure/score.h"
#include "memory_pressure/serialize.h"
#include "memory_pressure/trace.h"
#include "memory_pressure/velocity.h"
#include "memory_pressure/providers/storage.h"
#include "memory_pressure/providers/windows.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace memory_pressure;

namespace {

constexpr std::uint64_t kMiB = 1024 * 1024;
const PressureDomainId kGpu{1, 1};
const PressureDomainId kHost{1, 2};

// A provider whose samples the test writes.
class Scripted : public Provider {
public:
    explicit Scripted(std::string name = "scripted") : name_(std::move(name)) {}
    std::string name() const noexcept override { return name_; }
    bool supported() const noexcept override { return true; }
    ProviderSample sample(std::uint64_t now_ms) override {
        if (hook) hook();
        ProviderSample out = next;
        for (auto& o : out.observations) o.observed_at_ms = now_ms;
        return out;
    }
    ProviderSample next;
    std::function<void()> hook;

private:
    std::string name_;
};

DomainObservation reading(PressureDomainId id, DomainType type, std::uint64_t committed, std::uint64_t total = 1000 * kMiB) {
    DomainObservation o;
    o.id = id;
    o.type = type;
    o.total_capacity = total;
    o.committed = committed;
    o.resident = committed;
    o.available = total > committed ? total - committed : 0;
    o.confidence = Confidence::High;
    o.provenance = Provenance::SyntheticInput;
    o.validity = Validity::Valid;
    return o;
}

// A runtime with one scripted provider and its own clock.
struct Rig {
    PressureRuntime rt;
    std::shared_ptr<Scripted> provider = std::make_shared<Scripted>();
    std::uint64_t now = 1000;

    Rig() { rt.register_provider(provider); }
    std::shared_ptr<const Snapshot> see(std::vector<DomainObservation> obs, int times = 4) {
        provider->next.status = ProviderStatus::Healthy;
        provider->next.observations = std::move(obs);
        return again(times);
    }
    std::shared_ptr<const Snapshot> again(int times = 1) {
        std::shared_ptr<const Snapshot> s;
        for (int i = 0; i < times; ++i) s = rt.refresh(now += 100);
        return s;
    }
    void budget(PressureDomainId id, std::uint64_t hard) { Budget b; b.hard_capacity = hard; rt.set_budget(id, b); }
    DomainState state(PressureDomainId id) {
        const auto s = rt.current_snapshot();
        const DomainState* d = s->find_domain(id);
        return d ? *d : DomainState{};
    }
};

std::vector<PressureEvent> drain(Subscription& s) {
    std::vector<PressureEvent> v;
    PressureEvent e;
    while (s.try_pop(e)) v.push_back(e);
    return v;
}
int count(const std::vector<PressureEvent>& v, PressureEventType t) {
    int n = 0;
    for (const auto& e : v) if (e.type == t) ++n;
    return n;
}
bool has(const std::vector<ResponseAction>& v, ResponseAction a) { return std::find(v.begin(), v.end(), a) != v.end(); }

} // namespace

// ---------------------------------------------------------------- evidence --
TEST(failed_reading_is_not_zero_usage) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB)});
    EXPECT(r.state(kGpu).level == PressureLevel::Critical);
    DomainObservation failed;
    failed.id = kGpu;
    failed.type = DomainType::AcceleratorMemory;
    failed.validity = Validity::Failed;
    const auto s = r.see({failed}, 6);
    EXPECT(r.state(kGpu).level == PressureLevel::Critical);
    EXPECT(r.state(kGpu).committed == 960 * kMiB);
    EXPECT(r.state(kGpu).validity == Validity::Stale);
    EXPECT(s->stale_data && s->partial_data);
    EXPECT(r.rt.admit(kGpu, 1).decision == AdmissionDecision::Reject);
}

TEST(domain_never_read_is_unknown) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    DomainObservation failed;
    failed.id = kGpu;
    failed.type = DomainType::AcceleratorMemory;
    failed.validity = Validity::Failed;
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    const auto s = r.see({failed});
    EXPECT(s->domains.size() == 1);
    EXPECT(r.state(kGpu).level == PressureLevel::Unknown);
    EXPECT(s->aggregate_level == PressureLevel::Unknown);
    EXPECT(r.rt.admit(kGpu, 1).decision == AdmissionDecision::Defer);
    EXPECT(r.rt.backpressure(kGpu).max_new_allocation == 0);
    // The first reading ends that, and is no entry into pressure.
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)}, 1);
    EXPECT(r.state(kGpu).level == PressureLevel::Normal);
    EXPECT(count(drain(*sub), PressureEventType::PressureEntered) == 0);
}

TEST(stale_domain_is_admitted_with_caution) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)});
    EXPECT(r.rt.admit(kGpu, kMiB).decision == AdmissionDecision::Accept);
    r.provider->next.status = ProviderStatus::Failed;
    r.provider->next.observations.clear();
    const auto s = r.again();
    EXPECT(r.rt.admit(kGpu, kMiB).decision == AdmissionDecision::AcceptWithCaution);
    EXPECT(s->confidence != Confidence::High);
    EXPECT(r.rt.explain(kGpu).find("retained") != std::string::npos);
}

TEST(provider_exception_of_any_type_is_contained) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)});
    r.provider->hook = [] { throw 42; };
    bool escaped = false;
    try { r.again(); } catch (...) { escaped = true; }
    EXPECT(!escaped);
    EXPECT(r.rt.current_snapshot()->provider_health.at("scripted") == ProviderStatus::Failed);
    EXPECT(r.state(kGpu).validity == Validity::Stale);
}

TEST(provider_growth_counts_before_there_is_a_trend) {
    Rig r;
    auto o = reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB);
    o.growth_bytes_per_s = 5e6;
    r.see({o}, 1);
    EXPECT(r.state(kGpu).trend == TrendDirection::Rising);
    EXPECT(r.state(kGpu).trend_rate == 5e6);
    EXPECT(r.state(kGpu).growth_component > 0.0);
}

TEST(falling_usage_adds_no_growth) {
    Rig r;
    for (std::uint64_t used = 600; used >= 100; used -= 100) r.see({reading(kGpu, DomainType::AcceleratorMemory, used * kMiB)}, 1);
    EXPECT(r.state(kGpu).trend == TrendDirection::Falling);
    EXPECT(r.state(kGpu).growth_component == 0.0);
}

// ------------------------------------------------------------------ events --
TEST(provider_events_come_once_and_recovery_is_reported) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)});
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    r.provider->next.status = ProviderStatus::Failed;
    r.provider->next.observations.clear();
    r.again(5);
    auto ev = drain(*sub);
    EXPECT(count(ev, PressureEventType::ProviderFailed) == 1);
    EXPECT(count(ev, PressureEventType::ProviderStale) == 1);   // the retained domain
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)}, 3);
    EXPECT(count(drain(*sub), PressureEventType::ProviderRecovered) == 1);
}

TEST(budget_reserve_and_policy_changes_are_events) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)});
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    Budget b;
    b.hard_capacity = 900 * kMiB;
    b.emergency_reserve_bytes = 50 * kMiB;
    r.rt.set_budget(kGpu, b);
    PressurePolicy p = default_policy();
    p.thresholds.high_enter = 0.81;   // same version number
    r.rt.set_policy(p);
    const auto s = r.again();
    const auto ev = drain(*sub);
    EXPECT(count(ev, PressureEventType::BudgetChanged) == 1);
    EXPECT(count(ev, PressureEventType::ReserveChanged) == 1);
    EXPECT(count(ev, PressureEventType::PolicyChanged) == 1);
    EXPECT(s->events.count == ev.size());
    EXPECT(std::find(s->events.classes.begin(), s->events.classes.end(), to_string(PressureEventType::PolicyChanged)) != s->events.classes.end());
    r.again();
    EXPECT(drain(*sub).empty());
}

TEST(reserve_moved_to_another_purpose_is_an_event) {
    Rig r;
    Budget b;
    b.hard_capacity = 1000 * kMiB;
    b.reserves = {{ReserveKind::Checkpoint, "ckpt", 100 * kMiB}};
    r.rt.set_budget(kGpu, b);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 10 * kMiB)});
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    b.reserves = {{ReserveKind::Migration, "move", 100 * kMiB}};
    r.rt.set_budget(kGpu, b);
    r.again();
    EXPECT(count(drain(*sub), PressureEventType::ReserveChanged) == 1);
}

TEST(pressure_from_the_start_is_entered) {
    Rig r;
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    r.budget(kGpu, 100 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 200 * kMiB)}, 1);   // EXHAUSTED at once
    EXPECT(r.state(kGpu).level == PressureLevel::Exhausted);
    EXPECT(count(drain(*sub), PressureEventType::PressureEntered) == 1);
}

TEST(events_lost_to_a_smaller_bound_are_reported) {
    Rig r;
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    std::vector<DomainObservation> many;
    for (std::uint64_t i = 1; i <= 10; ++i) many.push_back(reading({5, i}, DomainType::HostMemory, kMiB));
    r.see(many, 1);
    EXPECT(sub->pending() > 2 && sub->dropped() == 0);
    PressurePolicy p = default_policy();
    p.max_queued_events = 2;
    r.rt.set_policy(p);
    const auto dropped = sub->dropped();
    EXPECT(dropped > 0);
    EXPECT(r.rt.stats().event_dropped == dropped);
    EXPECT(r.again()->events.dropped == dropped);
}

TEST(small_score_changes_keep_the_generation) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 100 * kMiB)}, 20);
    const auto before = r.rt.current_snapshot()->generation;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 100 * kMiB - 4096)}, 1);
    EXPECT(r.rt.current_snapshot()->generation == before);
}

TEST(domain_type_filter_is_applied) {
    Rig r;
    SubscriptionFilter f;
    f.domain_types = {DomainType::HostMemory};
    auto sub = r.rt.subscribe(f);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB), reading(kHost, DomainType::HostMemory, kMiB)}, 1);
    const auto ev = drain(*sub);
    EXPECT(ev.size() == 1);
    EXPECT(!ev.empty() && ev[0].domain == kHost);
}

TEST(policy_bounds_the_event_queue) {
    Rig r;
    PressurePolicy p = default_policy();
    p.max_queued_events = 2;
    r.rt.set_policy(p);
    auto sub = r.rt.subscribe(SubscriptionFilter{});
    std::vector<DomainObservation> many;
    for (std::uint64_t i = 1; i <= 10; ++i) many.push_back(reading({5, i}, DomainType::HostMemory, kMiB));
    r.see(many, 1);
    EXPECT(sub->pending() == 2);
    EXPECT(r.rt.stats().event_dropped == sub->dropped());
    EXPECT(sub->dropped() > 0);
    const auto dropped = sub->dropped();
    EXPECT(r.again()->events.dropped == dropped);
}

TEST(subscription_without_room_drops) {
    Subscription s(SubscriptionFilter{}, 0, EventOverflowPolicy::DropOldest);
    EXPECT(!s.push(PressureEvent{}));
    EXPECT(s.pending() == 0 && s.dropped() == 1 && s.delivered() == 0);
}

TEST(callback_events_are_not_dropped) {
    int calls = 0;
    Subscription s(SubscriptionFilter{}, 2, EventOverflowPolicy::DropOldest, [&](const PressureEvent&) { ++calls; });
    for (int i = 0; i < 10; ++i) s.push(PressureEvent{});
    EXPECT(calls == 10);
    EXPECT(s.delivered() == 10 && s.dropped() == 0 && s.pending() == 2);
}

TEST(callback_exception_does_not_leave_refresh) {
    Rig r;
    int other = 0;
    auto bad = r.rt.subscribe(SubscriptionFilter{}, [](const PressureEvent&) { throw std::runtime_error("subscriber"); });
    auto good = r.rt.subscribe(SubscriptionFilter{}, [&](const PressureEvent&) { ++other; });
    bool escaped = false;
    try { r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB)}, 1); } catch (...) { escaped = true; }
    EXPECT(!escaped);
    EXPECT(other > 0);
}

TEST(close_waits_for_a_running_callback) {
    std::atomic<bool> inside{false}, finished{false};
    auto s = std::make_shared<Subscription>(SubscriptionFilter{}, 8, EventOverflowPolicy::DropOldest, [&](const PressureEvent&) {
        inside = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        finished = true;
    });
    std::thread t([&] { s->push(PressureEvent{}); });
    while (!inside) std::this_thread::yield();
    s->close();
    EXPECT(finished);
    t.join();
}

TEST(callback_may_close_its_subscription) {
    Subscription* self = nullptr;
    Subscription s(SubscriptionFilter{}, 8, EventOverflowPolicy::DropOldest, [&](const PressureEvent&) { self->close(); });
    self = &s;
    s.push(PressureEvent{});
    EXPECT(s.closed());
}

// ------------------------------------------------------------------ policy --
TEST(response_rules_replace_the_built_in_actions) {
    Rig r;
    PressurePolicy p = default_policy();
    p.response_rules = {{PressureLevel::Critical, {ResponseAction::RequestReclaim}}};
    r.rt.set_policy(p);
    r.budget(kGpu, 1000 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB)});
    EXPECT(r.state(kGpu).level == PressureLevel::Critical);
    EXPECT(r.state(kGpu).responses == std::vector<ResponseAction>{ResponseAction::RequestReclaim});
}

TEST(aggregate_settings_change_the_score) {
    auto score = [](const std::function<void(AggregateConfig&)>& set) {
        Rig r;
        PressurePolicy p = default_policy();
        set(p.aggregate);
        r.rt.set_policy(p);
        r.budget(kGpu, 100 * kMiB);
        r.see({reading(kGpu, DomainType::AcceleratorMemory, 200 * kMiB), reading(kHost, DomainType::HostMemory, kMiB)});
        return r.rt.current_snapshot()->aggregate_score;
    };
    const double plain = score([](AggregateConfig&) {});
    EXPECT(score([](AggregateConfig& a) { a.bottleneck_penalty = 4.0; }) > plain);
    EXPECT(score([](AggregateConfig& a) { a.reserve_exhaustion_penalty = 8.0; }) > plain);
    EXPECT(score([](AggregateConfig& a) { a.role_weight[TierRole::Accelerator] = 9.0; }) > plain);
    EXPECT(score([](AggregateConfig& a) { a.role_weight[TierRole::Accelerator] = 9.0; a.consider_hierarchy = false; }) == plain);
}

TEST(aggregate_settings_are_validated) {
    PressurePolicy p = default_policy();
    p.aggregate.bottleneck_penalty = -1.0;
    EXPECT(validate_policy(p).has_value());
    p = default_policy();
    p.aggregate.role_weight[TierRole::Root] = std::numeric_limits<double>::infinity();
    EXPECT(validate_policy(p).has_value());
}

TEST(score_stays_in_range_for_the_largest_weights) {
    PressurePolicy p = default_policy();
    p.weights.utilization = p.weights.free_deficit = 1e308;   // finite, but not their sum
    EXPECT(!validate_policy(p).has_value());
    const double v = score_domain(1.0, true, 0.0, 0.0, 0.0, 0, Confidence::Authoritative, Validity::Valid, p.weights).value;
    EXPECT(v > 0.99 && v <= 1.0);
}

TEST(policy_and_budget_equality_cover_every_field) {
    PressurePolicy a = default_policy(), b = default_policy();
    EXPECT(a == b);
    b.hysteresis.recovery_delay_ms = 500.0;
    EXPECT(!(a == b));
    Budget x, y;
    x.hard_capacity = y.hard_capacity = 100;
    x.reserves.push_back({ReserveKind::Emergency, "a", 10});
    y.reserves.push_back({ReserveKind::Emergency, "b", 10});
    EXPECT(!(x == y));
}

TEST(policy_revision_names_the_settings) {
    PressurePolicy a = default_policy(), b = default_policy();
    EXPECT(a.revision() == b.revision());
    b.weights.growth_rate += 0.25;
    EXPECT(a.revision() != b.revision());
}

// ------------------------------------------------------------------ budget --
TEST(minimum_free_reserve_is_held_back) {
    Budget b;
    b.hard_capacity = 1000;
    b.minimum_free_reserve = 300;
    EXPECT(b.usable_capacity() == 700);
    b.emergency_reserve_bytes = 200;
    EXPECT(b.usable_capacity() == 700);
    b.emergency_reserve_bytes = 400;
    EXPECT(b.usable_capacity() == 600);
}

TEST(reserves_without_a_hard_capacity_are_refused) {
    Budget b;
    EXPECT(!validate_budget(b).has_value());
    b.emergency_reserve_bytes = 100 * kMiB;
    EXPECT(validate_budget(b).has_value());
    b = Budget{};
    b.minimum_free_reserve = 100 * kMiB;
    Rig r;
    EXPECT(r.rt.set_budget(kGpu, b).has_value());
    EXPECT(!budget_from_json(budget_to_json(b)).has_value());
}

TEST(budget_counts_while_the_provider_is_out) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 300 * kMiB)});
    r.provider->next.status = ProviderStatus::Failed;
    r.provider->next.observations.clear();
    r.again();
    EXPECT(r.rt.admit(kGpu, 200 * kMiB).decision == AdmissionDecision::AcceptWithCaution);

    auto sub = r.rt.subscribe(SubscriptionFilter{});
    r.budget(kGpu, 400 * kMiB);
    r.again();
    EXPECT(r.rt.admit(kGpu, 200 * kMiB).decision == AdmissionDecision::Defer);
    EXPECT(r.state(kGpu).available == 100 * kMiB);
    EXPECT(count(drain(*sub), PressureEventType::BudgetChanged) == 1);
    r.again(3);
    EXPECT(r.state(kGpu).level == PressureLevel::Elevated);
    EXPECT(r.state(kGpu).validity == Validity::Stale);
    EXPECT(r.state(kGpu).committed == 300 * kMiB);

    r.budget(kGpu, 200 * kMiB);
    r.again();
    EXPECT(r.rt.admit(kGpu, 1).decision == AdmissionDecision::Reject);
    r.rt.clear_budget(kGpu);
    r.again();
    EXPECT(!r.state(kGpu).governed);
    EXPECT(r.state(kGpu).available == 700 * kMiB);
}

TEST(soft_capacity_raises_the_level) {
    Rig r;
    Budget b;
    b.hard_capacity = 1000 * kMiB;
    b.soft_capacity = 200 * kMiB;
    r.rt.set_budget(kGpu, b);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 300 * kMiB)});
    EXPECT(r.state(kGpu).level == PressureLevel::Elevated);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 100 * kMiB)});
    EXPECT(r.state(kGpu).level == PressureLevel::Normal);
}

// ------------------------------------------------------------------ relief --
TEST(demotion_and_reclaim_are_both_requested) {
    Rig r;
    Budget b;
    b.hard_capacity = 1000 * kMiB;
    b.reclaim_target = 30 * kMiB;
    b.demotion_target = 70 * kMiB;
    r.rt.set_budget(kGpu, b);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB), reading(kHost, DomainType::HostMemory, kMiB)});
    const DomainResponse dr = r.rt.response_for(kGpu);
    std::uint64_t reclaim = 0, demote = 0;
    for (const auto& q : dr.requests) (q.is_reclaim() ? reclaim : demote) = q.target_bytes;
    EXPECT(has(dr.actions, ResponseAction::RequestDemotion) == (demote != 0));
    EXPECT(reclaim == 30 * kMiB);
    EXPECT(demote == 70 * kMiB);
    EXPECT(dr.relief && dr.relief->kind == dr.requests.front().kind);
}

TEST(relief_without_a_budget_asks_for_something) {
    Rig r;
    r.see({reading(kHost, DomainType::HostMemory, 960 * kMiB)});
    EXPECT(r.state(kHost).level == PressureLevel::Critical);
    const DomainResponse dr = r.rt.response_for(kHost);
    EXPECT(dr.relief && dr.relief->target_bytes == 250 * kMiB);
}

TEST(relief_is_at_most_what_is_committed) {
    Rig r;
    Budget b;
    b.hard_capacity = 100 * kMiB;
    b.emergency_reserve_bytes = 98 * kMiB;
    r.rt.set_budget(kGpu, b);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 4 * kMiB)});
    EXPECT(r.state(kGpu).level == PressureLevel::Exhausted);
    const DomainResponse dr = r.rt.response_for(kGpu);
    EXPECT(dr.relief && dr.relief->target_bytes <= 4 * kMiB);
}

TEST(no_demotion_into_an_unread_host) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    DomainObservation host;
    host.id = kHost;
    host.type = DomainType::HostMemory;
    host.validity = Validity::Failed;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB), host});
    EXPECT(!has(r.state(kGpu).responses, ResponseAction::RequestDemotion));
}

TEST(safe_bytes_agree_with_the_decision) {
    for (const std::uint64_t used : {100, 700, 860, 960, 1100}) {
        Rig r;
        r.budget(kGpu, 1000 * kMiB);
        r.see({reading(kGpu, DomainType::AcceleratorMemory, used * kMiB, 2000 * kMiB)}, 8);
        const std::uint64_t safe = r.rt.admit(kGpu, 0).safe_bytes;
        if (safe > 0) {
            const auto fits = r.rt.admit(kGpu, safe).decision;
            EXPECT(fits == AdmissionDecision::Accept || fits == AdmissionDecision::AcceptWithCaution);
        }
        const auto above = r.rt.admit(kGpu, safe + 1).decision;
        EXPECT(above == AdmissionDecision::Defer || above == AdmissionDecision::Reject);
        EXPECT(safe != 0 || r.rt.backpressure(kGpu).max_new_allocation == 0);
    }
}

// --------------------------------------------------------------- telemetry --
TEST(queries_are_counted) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB)}, 1);
    const auto before = r.rt.stats().query_count;
    r.rt.admit(kGpu, 1);
    r.rt.backpressure(kGpu);
    r.rt.explain(kGpu);
    r.rt.response_for(kGpu);
    EXPECT(r.rt.stats().query_count == before + 4);
}

TEST(level_times_and_peak_follow_the_episode) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB)}, 1);
    EXPECT(r.state(kGpu).entered_level_at_ms == r.now);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB)});
    EXPECT(r.state(kGpu).peak_level == static_cast<std::uint64_t>(severity_rank(PressureLevel::Critical)));
    r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB)}, 12);
    EXPECT(r.state(kGpu).level == PressureLevel::Normal);
    EXPECT(r.state(kGpu).peak_level == 0);
}

TEST(history_limit_applies_at_once) {
    Rig r;
    r.see({reading(kGpu, DomainType::AcceleratorMemory, kMiB)}, 5);
    const auto first = r.rt.current_snapshot()->id - 4;
    EXPECT(r.rt.snapshot_by_id(first) != nullptr);
    r.rt.set_history_limit(2);
    EXPECT(r.rt.snapshot_by_id(first) == nullptr);
}

// ------------------------------------------------------------------- clock --
TEST(hysteresis_survives_a_clock_that_goes_back) {
    HysteresisConfig c;
    c.escalation_delay_ms = 1000.0;
    HysteresisState h(c);
    h.update(PressureLevel::Critical, 100000);
    h.update(PressureLevel::Critical, 100100);
    h.update(PressureLevel::Critical, 50000);
    EXPECT(h.current() == PressureLevel::Normal);
    h.update(PressureLevel::Critical, 51001);
    EXPECT(h.current() == PressureLevel::Critical);
}

TEST(trend_restarts_when_the_clock_goes_back) {
    TrendEstimator t;
    t.add_sample(100, 100000);
    t.add_sample(200, 101000);
    t.add_sample(300, 5000);
    t.add_sample(400, 6000);
    t.add_sample(500, 7000);
    const auto e = t.estimate();
    EXPECT(e.direction == TrendDirection::Rising);
    EXPECT(std::fabs(e.rate - 100.0) < 1.0);
}

// -------------------------------------------------------------------- json --
TEST(json_keeps_64_bit_integers) {
    const std::uint64_t big = (std::numeric_limits<std::uint64_t>::max)();
    const std::int64_t low = (std::numeric_limits<std::int64_t>::min)();
    for (const std::uint64_t v : {big, big - 1, (1ULL << 53) + 1, 1ULL << 63}) {
        const auto back = json_parse(json_dump(Json(v)));
        EXPECT(back && back->as_uint64() == v);
    }
    const auto back = json_parse(json_dump(Json(low)));
    EXPECT(back && back->as_int64() == low);
    EXPECT(!Json(big).as_int64().has_value());
    EXPECT(!Json(low).as_uint64().has_value());
}

TEST(large_capacities_round_trip) {
    Budget b;
    b.hard_capacity = (std::numeric_limits<std::uint64_t>::max)();
    b.emergency_reserve_bytes = (1ULL << 60) + 1;
    const auto text = json_dump(budget_to_json(b));
    const auto parsed = json_parse(text);
    const auto back = parsed ? budget_from_json(*parsed) : std::nullopt;
    EXPECT(back && *back == b);
}

TEST(json_copies_are_independent) {
    Json a = Json::object();
    a["x"] = Json(1.5);
    Json b = a;
    b["x"] = Json(2.5);
    EXPECT(a.find("x")->as_number() == 1.5);
}

TEST(json_refuses_a_member_given_twice) {
    EXPECT(!json_parse(R"({"hard_capacity": 1, "hard_capacity": 2})").has_value());
    EXPECT(json_parse(R"({"a": 1, "b": 2})").has_value());
}

TEST(json_visit_reaches_nested_values) {
    const auto j = json_parse(R"({"a": [1, 2, {"b": 3}]})");
    int numbers = 0;
    j->visit([&](const Json& v) { if (v.is_number()) ++numbers; });
    EXPECT(numbers == 3);
}

TEST(json_can_read_overflow_as_infinity) {
    EXPECT(!json_parse("1e400").has_value());
    JsonParseLimits lim;
    lim.reject_non_finite = false;
    const auto j = json_parse("-1e400", lim);
    EXPECT(j && j->as_number() == -std::numeric_limits<double>::infinity());
}

TEST(policy_round_trip_keeps_every_setting) {
    PressurePolicy p = default_policy();
    p.version = 9;
    p.name = "all";
    p.aggregate.consider_hierarchy = false;
    p.aggregate.role_weight[TierRole::Accelerator] = 2.5;
    p.aggregate.bottleneck_penalty = 1.5;
    p.aggregate.reserve_exhaustion_penalty = 1.75;
    p.aggregate.response_feasibility_penalty = 0.25;
    p.freshness.default_max_age_us = 123456;
    p.freshness.per_provider_max_age_us["storage"] = 42;
    p.response_rules.push_back({PressureLevel::High, {ResponseAction::RequestReclaim}});
    p.max_queued_events = 17;
    p.hysteresis.escalation_delay_ms = 12.5;
    const auto back = policy_from_json(*json_parse(json_dump(policy_to_json(p))));
    EXPECT(back && *back == p);
}

TEST(readers_refuse_wrong_values) {
    auto changed = [](Json j, const char* key, Json value) { j[key] = std::move(value); return j; };
    Budget b;
    b.hard_capacity = 100;
    const Json budget = budget_to_json(b);
    EXPECT(budget_from_json(budget).has_value());
    EXPECT(!budget_from_json(changed(budget, "soft_capacity", Json("50"))).has_value());
    EXPECT(!budget_from_json(changed(budget, "minimum_free_reserve", Json(-5.0))).has_value());
    EXPECT(!budget_from_json(*json_parse(R"({"hard_capacity": 100, "reserves": [{"kind": "EMERGENCY", "bytes": "ten"}]})")).has_value());

    const Json policy = policy_to_json(default_policy());
    EXPECT(policy_from_json(policy).has_value());
    EXPECT(!policy_from_json(changed(policy, "max_relief_bytes", Json("all"))).has_value());
    Json h = *policy.find("hysteresis");
    EXPECT(!policy_from_json(changed(policy, "hysteresis", changed(h, "min_dwell_observations", Json(4294967298.0)))).has_value());
    EXPECT(!policy_from_json(changed(policy, "response_rules", *json_parse(R"([{"level": "HIHG", "actions": []}])"))).has_value());
    EXPECT(!policy_from_json(changed(policy, "response_rules", *json_parse(R"([{"level": "HIGH", "actions": ["RECLAIM_IT"]}])"))).has_value());

    const Json obs = observation_to_json(reading(kGpu, DomainType::AcceleratorMemory, 5));
    EXPECT(observation_from_json(obs).has_value());
    EXPECT(!observation_from_json(changed(obs, "validity", Json("FINE"))).has_value());
    EXPECT(!observation_from_json(changed(obs, "allocation_failures", Json(1e12))).has_value());
}

TEST(snapshot_text_round_trip_is_exact) {
    Rig r;
    r.budget(kGpu, 1000 * kMiB);
    r.see({reading(kGpu, DomainType::AcceleratorMemory, 960 * kMiB), reading(kHost, DomainType::HostMemory, 7)}, 1);
    const auto s = r.rt.current_snapshot();
    const std::string text = json_dump(snapshot_to_json(*s));
    const auto back = snapshot_from_json(*json_parse(text));
    EXPECT(back && json_dump(snapshot_to_json(*back)) == text);
    EXPECT(back && !back->events.classes.empty());
}

// --------------------------------------------------------------- providers --
TEST(trace_replays_provider_health_and_its_end) {
    auto trace = std::make_shared<PressureTrace>();
    TraceFrame f;
    f.timestamp_ms = 1000;
    f.observations.push_back(reading(kGpu, DomainType::AcceleratorMemory, 5));
    trace->frames.push_back(f);
    f.provider_health["cuda.driver"] = ProviderStatus::Stale;
    trace->frames.push_back(f);
    TraceProvider p(trace);
    EXPECT(p.sample(1000).status == ProviderStatus::Healthy);
    EXPECT(p.sample(1100).status == ProviderStatus::Stale);
    EXPECT(p.sample(1200).status == ProviderStatus::Unavailable);
}

TEST(last_state_of_a_trace_is_kept) {
    auto trace = std::make_shared<PressureTrace>();
    TraceFrame f;
    f.timestamp_ms = 1000;
    f.observations.push_back(reading(kGpu, DomainType::AcceleratorMemory, 5));
    trace->frames.push_back(f);
    PressureRuntime rt;
    rt.register_provider(std::make_shared<TraceProvider>(trace));
    rt.refresh(1000);
    const auto s = rt.refresh(1100);
    EXPECT(s->domains.size() == 1);
    EXPECT(s->stale_data);
}

TEST(storage_paths_are_utf8) {
    const auto dir = std::filesystem::temp_directory_path() / u8"mp-w\u00f6rk-\u4fdd\u5b58";
    std::filesystem::create_directories(dir);
    const std::u8string u8 = dir.u8string();
    StorageProvider p(std::string(u8.begin(), u8.end()));
    const auto s = p.sample(1);
    EXPECT(s.status == ProviderStatus::Healthy);
    EXPECT(s.observations.size() == 1 && s.observations[0].total_capacity > 0);
    std::filesystem::remove(dir);
}

TEST(two_storage_providers_coexist) {
    PressureRuntime rt;
    PressurePolicy p = default_policy();
    p.freshness.per_provider_max_age_us["storage"] = 0;
    rt.set_policy(p);
    rt.register_provider(std::make_shared<StorageProvider>("."));
    rt.register_provider(std::make_shared<StorageProvider>(".."));
    EXPECT(rt.refresh(1000)->domains.size() == 2);
}

#ifdef _WIN32
TEST(process_commit_sees_the_system_limit) {
    WindowsHostProvider p;
    bool seen = false;
    for (const auto& o : p.sample(1).observations) {
        if (o.type != DomainType::ProcessCommit) continue;
        seen = true;
        EXPECT(o.usable_capacity && *o.usable_capacity == o.committed + o.available);
    }
    EXPECT(seen);
}
#endif
