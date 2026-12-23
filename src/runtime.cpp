#include "memory_pressure/runtime.h"
#include "memory_pressure/score.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <unordered_set>

namespace memory_pressure {

namespace {

double clamp01(double v) noexcept { if (v < 0.0) return 0.0; if (v > 1.0) return 1.0; return v; }

double utilization_for(std::uint64_t committed, std::uint64_t usable) noexcept {
    // Nothing usable: whatever is committed is already at the ceiling.  (With
    // nothing committed either there is no evidence of pressure.)
    if (usable == 0) return committed > 0 ? 1.0 : 0.0;
    return static_cast<double>(committed) / static_cast<double>(usable);
}

bool is_accelerator(DomainType t) noexcept { return t == DomainType::AcceleratorMemory; }
bool is_hostlike(DomainType t) noexcept {
    return t == DomainType::HostMemory || t == DomainType::PinnedHostMemory ||
           t == DomainType::SharedHostMemory || t == DomainType::ProcessCommit ||
           t == DomainType::SystemCommit;
}

TierRole role_for(DomainType t) noexcept {
    if (is_accelerator(t)) return TierRole::Accelerator;
    if (t == DomainType::HostMemory || t == DomainType::SystemCommit || t == DomainType::ProcessCommit) return TierRole::Root;
    if (t == DomainType::PinnedHostMemory || t == DomainType::SharedHostMemory) return TierRole::Staging;
    if (t == DomainType::PersistentStorageCapacity || t == DomainType::FileBackedMemory) return TierRole::Persistent;
    return TierRole::Custom;
}

// What one relief request asks for: the budget's own target, or a share of the
// capacity that grows with the level.  Nobody can give back more than is there.
std::uint64_t relief_bytes_for(ReliefRequest::Kind kind, const DomainState& d) noexcept {
    const std::uint64_t target = kind == ReliefRequest::Kind::Reclaim ? d.budget.reclaim_target : d.budget.demotion_target;
    std::uint64_t bytes = target;
    if (bytes == 0) {
        switch (d.level) {
            case PressureLevel::High:      bytes = d.total_capacity / 8; break;
            case PressureLevel::Critical:  bytes = d.total_capacity / 4; break;
            case PressureLevel::Exhausted: bytes = d.total_capacity / 2; break;
            default: break;
        }
    }
    return std::min(bytes, d.committed);
}

// The largest request admit() lets through.
std::uint64_t admissible_bytes(const DomainState& d) noexcept {
    switch (d.level) {
        case PressureLevel::Normal:   return d.available;
        case PressureLevel::Elevated: return d.available / 2;
        case PressureLevel::High:     return d.available / 4;
        default:                      return 0;
    }
}

std::uint32_t severity_of(const DomainState& d) noexcept {
    return static_cast<std::uint32_t>(std::max(0, severity_rank(d.level)));
}

std::string build_explanation(const DomainState& d) {
    std::string s;
    s += std::string(to_string(d.type)) + " is " + std::string(to_string(d.level));
    s += " because governed capacity=" + std::to_string(d.total_capacity);
    s += " committed=" + std::to_string(d.committed);
    s += " available=" + std::to_string(d.available);
    s += " reserved=" + std::to_string(d.reserved_bytes);
    s += " utilization=" + std::to_string(d.utilization);
    s += " score=" + std::to_string(d.score);
    s += " trend=" + std::string(to_string(d.trend));
    return s;
}

std::vector<ResponseAction> initial_actions(PressureLevel level) {
    switch (level) {
        case PressureLevel::Normal:    return {ResponseAction::None};
        case PressureLevel::Elevated:  return {ResponseAction::Warn};
        case PressureLevel::High:      return {ResponseAction::Warn, ResponseAction::RequestReclaim};
        case PressureLevel::Critical:  return {ResponseAction::RequestDemotion, ResponseAction::RequestReclaim,
                                               ResponseAction::ReduceAdmission, ResponseAction::Throttle};
        case PressureLevel::Exhausted: return {ResponseAction::EmergencyStopGrowth, ResponseAction::RejectNewWork,
                                               ResponseAction::RequestDemotion, ResponseAction::RequestReclaim};
        case PressureLevel::Unknown:   return {ResponseAction::None};
    }
    return {ResponseAction::None};
}

// The policy's rule for the level; without one, the built-in actions.
std::vector<ResponseAction> actions_for(PressureLevel level, const PressurePolicy& policy) {
    for (const auto& rule : policy.response_rules) if (rule.level == level) return rule.actions;
    return initial_actions(level);
}

} // anonymous namespace

PressureRuntime::PressureRuntime() {
    policy_ = std::make_shared<const PressurePolicy>(default_policy());
    current_snapshot_ = std::make_shared<const Snapshot>(Snapshot{});
}

PressureRuntime::~PressureRuntime() {
    std::vector<std::shared_ptr<Subscription>> subs;
    {
        std::lock_guard<std::mutex> lk(registry_mutex_);
        subs.swap(subscriptions_);
    }
    // close() waits for a running callback, which may need the registry itself.
    for (auto& s : subs) if (s) s->close();
}

std::shared_ptr<const PressurePolicy> PressureRuntime::current_policy() const {
    // The policy is immutable, the pointer to it is not: it is read and
    // replaced from different threads, so both happen under the same lock.
    std::lock_guard<std::mutex> lk(policy_mutex_);
    return policy_;
}

std::optional<std::string> PressureRuntime::set_policy(PressurePolicy p) {
    auto err = validate_policy(p);
    if (err) return err;
    auto next = std::make_shared<const PressurePolicy>(std::move(p));
    std::uint64_t lost = 0;
    {
        std::lock_guard<std::mutex> rl(refresh_mutex_);
        // The debounce configuration changes; what each domain has resolved to
        // does not.  Replacing the policy must not read as a recovery.
        for (auto& kv : domain_states_) kv.second.hysteresis.reconfigure(next->hysteresis);
        const auto max_queue = static_cast<std::size_t>(std::min<std::uint64_t>(next->max_queued_events, ~std::size_t{0}));
        // Under the registry lock, so that a new subscription gets either bound whole.
        std::lock_guard<std::mutex> gl(registry_mutex_);
        for (auto& s : subscriptions_) if (s) lost += s->set_max_queue(max_queue);
        lost_events_ += lost;
        std::lock_guard<std::mutex> pl(policy_mutex_);
        policy_ = std::move(next);
    }
    {
        std::lock_guard<std::mutex> sl(stats_mutex_);
        ++stats_.policy_changes;
        stats_.event_dropped += lost;
    }
    return std::nullopt;
}

void PressureRuntime::register_provider(std::shared_ptr<Provider> p) {
    if (!p) return;
    std::string name = p->name();
    std::lock_guard<std::mutex> lk(registry_mutex_);
    providers_[std::move(name)] = std::move(p);
}

std::optional<std::string> PressureRuntime::set_budget(const PressureDomainId& id, const Budget& b) {
    auto err = validate_budget(b);
    if (err) return err;
    std::lock_guard<std::mutex> lk(config_mutex_);
    budgets_[id] = b;
    return std::nullopt;
}

void PressureRuntime::clear_budget(const PressureDomainId& id) {
    std::lock_guard<std::mutex> lk(config_mutex_);
    budgets_.erase(id);
}

std::shared_ptr<Subscription> PressureRuntime::subscribe(
    SubscriptionFilter filter, std::function<void(const PressureEvent&)> cb) {
    std::lock_guard<std::mutex> lk(registry_mutex_);
    const auto max_queue = static_cast<std::size_t>(std::min<std::uint64_t>(current_policy()->max_queued_events, ~std::size_t{0}));
    auto s = std::make_shared<Subscription>(std::move(filter), max_queue, EventOverflowPolicy::DropOldest, std::move(cb));
    subscriptions_.push_back(s);
    return s;
}

void PressureRuntime::close_subscription(const std::shared_ptr<Subscription>& s) {
    if (!s) return;
    s->close();
    // A closed subscription is no longer the runtime's to keep.
    std::lock_guard<std::mutex> lk(registry_mutex_);
    subscriptions_.erase(std::remove(subscriptions_.begin(), subscriptions_.end(), s), subscriptions_.end());
}

std::shared_ptr<const Snapshot> PressureRuntime::current_snapshot() const {
    std::lock_guard<std::mutex> lk(current_mutex_);
    return current_snapshot_;
}

std::shared_ptr<const Snapshot> PressureRuntime::snapshot_by_id(std::uint64_t id) const {
    std::lock_guard<std::mutex> lk(current_mutex_);
    for (const auto& s : history_) if (s && s->id == id) return s;
    return nullptr;
}

void PressureRuntime::set_history_limit(std::size_t n) {
    std::lock_guard<std::mutex> lk(current_mutex_);
    history_limit_ = n;
    while (history_.size() > history_limit_) history_.pop_front();
}

RuntimeStats PressureRuntime::stats() const {
    std::lock_guard<std::mutex> lk(stats_mutex_);
    return stats_;
}

// ---------------------------------------------------------------- refresh ---
std::shared_ptr<const Snapshot> PressureRuntime::refresh(std::uint64_t now_ms) {
    std::unique_lock<std::mutex> rl(refresh_mutex_);
    const auto pol = current_policy();
    const auto prev_snap = current_snapshot();   // never null

    const auto start_clock = std::chrono::steady_clock::now();

    std::unordered_map<PressureDomainId, Budget, PressureDomainIdHash> bm;
    {
        std::lock_guard<std::mutex> cl(config_mutex_);
        bm = budgets_;
    }

    auto new_snap = std::make_shared<Snapshot>();
    new_snap->id = ++snapshot_id_;
    new_snap->timestamp_ms = now_ms;
    new_snap->policy_version = pol->version;
    new_snap->policy_name = pol->name;

    std::unordered_map<PressureDomainId, const DomainState*, PressureDomainIdHash> before;
    for (const auto& pd : prev_snap->domains) before.emplace(pd.id, &pd);

    std::map<std::string, ProviderStatus> health;
    std::map<std::string, std::string> provider_errors;

    struct ProvObs { std::string name; std::vector<DomainObservation> obs; };
    std::vector<ProvObs> all;
    std::vector<PressureEvent> pending_events;
    // The generation is known only at the end; every event gets it then.
    auto emit = [&](PressureEventType type, std::string detail, const DomainState* domain = nullptr, std::uint32_t severity = 0) {
        PressureEvent e;
        e.id = ++event_id_;
        e.type = type;
        e.timestamp_ms = now_ms;
        if (domain) { e.domain = domain->id; e.domain_type = domain->type; }
        e.detail = std::move(detail);
        e.severity_rank = severity;
        pending_events.push_back(std::move(e));
    };

    std::vector<std::shared_ptr<Provider>> provs;
    {
        std::lock_guard<std::mutex> lk(registry_mutex_);
        for (auto& kv : providers_) provs.push_back(kv.second);
    }

    for (auto& prov : provs) {
        const std::string name = prov->name();
        ProviderSample sample;
        auto threw = [&](const std::string& what) {
            sample = ProviderSample{};
            sample.status = ProviderStatus::Failed;
            sample.error = "threw: " + what;
        };
        try {
            sample = prov->sample(now_ms);
        } catch (const std::exception& e) {
            threw(e.what());
        } catch (...) {
            threw("not a std::exception");
        }
        if (sample.status == ProviderStatus::Failed) {
            { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.provider_failures; }
            new_snap->warnings.push_back(name + " failed: " + sample.error);
            new_snap->partial_data = true;
        } else if (sample.status == ProviderStatus::Stale) {
            new_snap->warnings.push_back(name + " stale");
            new_snap->stale_data = true;
        } else if (sample.status == ProviderStatus::Partial) {
            if (!sample.error.empty()) new_snap->warnings.push_back(name + " partial: " + sample.error);
            new_snap->partial_data = true;
        } else if (sample.status == ProviderStatus::Unavailable) {
            new_snap->partial_data = true;
        }
        health[name] = sample.status;
        provider_errors[name] = std::move(sample.error);
        all.push_back(ProvObs{name, std::move(sample.observations)});
    }

    std::vector<DomainState> domains;
    std::unordered_set<PressureDomainId, PressureDomainIdHash> observed_ids;
    std::unordered_set<PressureDomainId, PressureDomainIdHash> unread_ids;   // reported, but without a reading
    std::uint64_t obs_count = 0;
    std::uint64_t stale_count = 0;

    // `retained`: not a new sample but the last reading of a domain whose
    // provider is out, interpreted again because its budget changed.
    auto interpret = [&](ProvObs& po, bool retained) {
        bool provider_marked_stale = false;
        for (auto& obs : po.obs) {
            if (!retained && !observed_ids.insert(obs.id).second) {
                // One domain, one interpretation per cycle.  A second observation
                // of the same id would step its debounce twice and repeat the
                // domain in the snapshot.
                new_snap->warnings.push_back(po.name + " repeated domain " + obs.id.to_hex() + "; ignored");
                continue;
            }

            // Policy freshness: data older than the provider's bound is stale,
            // whatever the provider says about it.  (An unstamped observation
            // has no age to judge.)
            if (obs.observed_at_ms != 0 && obs.observed_at_ms < now_ms) {
                // Providers of one kind ("storage:<path>") can share a bound.
                auto fit = pol->freshness.per_provider_max_age_us.find(po.name);
                if (fit == pol->freshness.per_provider_max_age_us.end()) {
                    fit = pol->freshness.per_provider_max_age_us.find(po.name.substr(0, po.name.find(':')));
                }
                const std::uint64_t max_age_us = fit != pol->freshness.per_provider_max_age_us.end()
                    ? fit->second : pol->freshness.default_max_age_us;
                if (now_ms - obs.observed_at_ms > max_age_us / 1000ULL &&
                    (obs.validity == Validity::Valid || obs.validity == Validity::Partial)) {
                    obs.validity = Validity::Stale;
                }
            }
            if (obs.validity == Validity::Stale && !retained) {
                ++stale_count;
                new_snap->stale_data = true;
                auto hs = health.find(po.name);
                if (!provider_marked_stale && hs != health.end() &&
                    (hs->second == ProviderStatus::Healthy || hs->second == ProviderStatus::Partial)) {
                    hs->second = ProviderStatus::Stale;
                    new_snap->warnings.push_back(po.name + " stale");
                }
                provider_marked_stale = true;
            }

            const auto bit = bm.find(obs.id);
            const bool governed = bit != bm.end() && bit->second.hard_capacity != 0;
            Budget bud = governed ? bit->second : default_budget();

            if (obs.validity == Validity::Failed || obs.validity == Validity::Unavailable) {
                // The provider knows the domain but could not read it.  Its
                // zeros are no measurement: read as one, they would report an
                // idle domain and admit work.  What was known before is kept
                // below; a domain never read before is UNKNOWN.
                new_snap->partial_data = true;
                unread_ids.insert(obs.id);
                if (!before.contains(obs.id)) {
                    DomainState ds;
                    ds.id = obs.id;
                    ds.type = obs.type;
                    ds.provider = po.name;
                    ds.native_resource_id = obs.native_resource_id;
                    ds.budget = bud;
                    ds.governed = governed;
                    ds.confidence = obs.confidence == Confidence::Unknown ? Confidence::Unknown : Confidence::Low;
                    ds.provenance = obs.provenance;
                    ds.validity = obs.validity;
                    ds.timestamp_ms = now_ms;
                    domains.push_back(std::move(ds));
                }
                continue;
            }

            auto it = domain_states_.find(obs.id);
            if (it == domain_states_.end()) {
                it = domain_states_.emplace(obs.id, DomainRuntimeState(pol->hysteresis, 16)).first;
                it->second.entered_level_at_ms = now_ms;
            }
            DomainRuntimeState& st = it->second;

            const std::uint64_t usable = governed ? bud.usable_capacity()
                                                  : (obs.usable_capacity.value_or(obs.total_capacity));
            const double util = utilization_for(obs.committed, usable);

            if (!retained) {
                st.trend.add_sample(obs.committed, now_ms);
                st.last = obs;
                st.rebudgeted = false;
            }
            TrendEstimate te = st.trend.estimate();
            if (te.samples < 2 && std::isfinite(obs.growth_bytes_per_s) && obs.growth_bytes_per_s != 0.0) {
                // One sample has no slope of its own; the provider has measured one.
                te.rate = obs.growth_bytes_per_s;
                te.direction = te.rate > 0.0 ? TrendDirection::Rising : TrendDirection::Falling;
                te.confidence = 0.5;
            }

            const PressureLevel prev = st.hysteresis.current();
            PressureLevel raw = evaluate_level(util, prev, pol->thresholds);
            if (bud.soft_capacity && obs.committed > *bud.soft_capacity &&
                severity_rank(raw) < severity_rank(PressureLevel::Elevated)) {
                raw = PressureLevel::Elevated;   // past the soft limit
            }
            const PressureLevel resolved = st.hysteresis.update(raw, now_ms);
            if (resolved != prev) {
                st.entered_level_at_ms = now_ms;
                { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.pressure_transitions; }
            }
            const auto rank = static_cast<std::uint64_t>(std::max(0, severity_rank(resolved)));
            // Back at NORMAL the episode is over, and its peak with it.
            st.peak_level_rank = rank == 0 ? 0 : std::max(st.peak_level_rank, rank);

            const std::uint64_t available = usable > obs.committed ? usable - obs.committed : 0;
            const double free_fraction = usable > 0 ? static_cast<double>(available) / static_cast<double>(usable) : 0.0;
            const double reserve_deficit = (obs.committed > usable)
                ? clamp01(static_cast<double>(obs.committed - usable) / static_cast<double>(std::max<std::uint64_t>(usable, 1)))
                : 0.0;
            double growth_factor = 0.0;
            if (te.direction == TrendDirection::Rising) growth_factor = te.confidence;

            const PressureScore sc = score_domain(util, governed, free_fraction, reserve_deficit,
                growth_factor, obs.allocation_failures, obs.confidence, obs.validity, pol->weights);

            DomainState ds;
            ds.id = obs.id;
            ds.type = obs.type;
            ds.provider = po.name;
            ds.native_resource_id = obs.native_resource_id;
            ds.budget = bud;
            ds.governed = governed;
            ds.total_capacity = governed ? bud.hard_capacity : obs.total_capacity;
            ds.usable_capacity = usable;
            ds.reserved_bytes = governed ? std::max(bud.reserve_bytes(), bud.minimum_free_reserve) : obs.reserved.value_or(0);
            ds.committed = obs.committed;
            ds.resident = obs.resident;
            ds.available = available;
            ds.reclaimable = obs.reclaimable.value_or(0);
            ds.utilization = util;
            ds.level = resolved;
            ds.previous_level = prev;
            ds.in_hysteresis_hold = st.hysteresis.in_hold();
            ds.level_hold_observations = st.hysteresis.pending_observations();
            ds.score = sc.value;
            ds.utilization_component = sc.utilization_component;
            ds.free_deficit_component = sc.free_deficit_component;
            ds.reserve_deficit_component = sc.reserve_deficit_component;
            ds.growth_component = sc.growth_component;
            ds.allocation_failure_component = sc.allocation_failure_component;
            ds.stigma = sc.confidence_penalty + sc.stale_penalty;
            ds.trend = te.direction;
            ds.trend_rate = te.rate;
            ds.trend_confidence = te.confidence;
            ds.trend_window_samples = te.samples;
            ds.confidence = obs.confidence;
            // Evidence that is stale or failed is never better than low confidence.
            if ((obs.validity == Validity::Stale || obs.validity == Validity::Failed) &&
                obs.confidence != Confidence::Unknown) {
                ds.confidence = Confidence::Low;
            }
            ds.provenance = obs.provenance;
            ds.validity = obs.validity;
            ds.timestamp_ms = now_ms;
            ds.entered_level_at_ms = st.entered_level_at_ms;
            ds.peak_level = st.peak_level_rank;

            domains.push_back(std::move(ds));
            if (!retained) ++obs_count;
        }
    };
    for (auto& po : all) interpret(po, false);

    // Provider health: reported when it changes.
    for (const auto& [name, status] : health) {
        const auto was = prev_snap->provider_health.find(name);
        const bool known = was != prev_snap->provider_health.end();
        if (known && was->second == status) continue;
        const std::string& error = provider_errors[name];
        const std::string why = error.empty() ? std::string() : ": " + error;
        switch (status) {
            case ProviderStatus::Failed:      emit(PressureEventType::ProviderFailed, name + " failed" + why); break;
            case ProviderStatus::Unavailable: emit(PressureEventType::ProviderFailed, name + " unavailable" + why); break;
            case ProviderStatus::Stale:       emit(PressureEventType::ProviderStale, name + " is stale" + why); break;
            case ProviderStatus::Healthy:
            case ProviderStatus::Partial:
                if (known && was->second != ProviderStatus::Healthy && was->second != ProviderStatus::Partial) {
                    emit(PressureEventType::ProviderRecovered, name + " recovered");
                }
                break;
        }
    }

    std::unordered_set<PressureDomainId, PressureDomainIdHash> retained_ids;
    for (const auto& pd : prev_snap->domains) {
        const bool unread = unread_ids.contains(pd.id);
        if (observed_ids.contains(pd.id) && !unread) continue;
        const auto hh = health.find(pd.provider);
        const ProviderStatus ph = (hh == health.end()) ? ProviderStatus::Unavailable : hh->second;
        if (unread || ph == ProviderStatus::Failed || ph == ProviderStatus::Stale || ph == ProviderStatus::Unavailable) {
            DomainState keeper = pd;
            keeper.previous_level = pd.level;
            // A budget that is set, changed or cleared while the provider is
            // out counts now, for the last reading, not when it comes back.
            const auto bit = bm.find(pd.id);
            keeper.governed = bit != bm.end() && bit->second.hard_capacity != 0;
            keeper.budget = keeper.governed ? bit->second : default_budget();
            const auto st = domain_states_.find(pd.id);
            if (st != domain_states_.end()) {
                if (!(keeper.budget == pd.budget)) st->second.rebudgeted = true;
                if (st->second.rebudgeted) {
                    ProvObs last{pd.provider, {st->second.last}};
                    last.obs.front().validity = Validity::Stale;
                    interpret(last, true);
                    keeper = std::move(domains.back());
                    domains.pop_back();
                }
            }
            if (pd.level != PressureLevel::Unknown) {
                keeper.validity = Validity::Stale;
                keeper.confidence = Confidence::Low;
            }
            keeper.timestamp_ms = now_ms;
            new_snap->stale_data = true;
            if (pd.validity == Validity::Valid || pd.validity == Validity::Partial) {
                emit(PressureEventType::ProviderStale, "retained stale: " + pd.provider, &pd);
            }
            retained_ids.insert(pd.id);
            domains.push_back(std::move(keeper));
        } else {
            emit(PressureEventType::DomainRemoved, "domain removed", &pd);
            domain_states_.erase(pd.id);
        }
    }

    for (const auto& d : domains) {
        if (!before.contains(d.id)) emit(PressureEventType::DomainAdded, "domain " + std::string(to_string(d.type)) + " added", &d);
    }

    // Cross-tier response policy.
    std::uint32_t host_sev = 0;
    bool host_present = false;
    for (const auto& d : domains) {
        // A host tier nobody could read is no place to demote to.
        if (is_hostlike(d.type) && is_known_level(d.level)) { host_present = true; host_sev = std::max(host_sev, severity_of(d)); }
    }
    std::vector<bool> infeasible(domains.size(), false);
    for (std::size_t i = 0; i < domains.size(); ++i) {
        DomainState& d = domains[i];
        d.responses = actions_for(d.level, *pol);
        // Demotion is only safe when the host tier can actually accept the
        // displaced bytes.  If the host is at or above CRITICAL, drop the
        // demotion recommendation for any elevated accelerator (High, Critical,
        // or Exhausted) so we never suggest moving pressure into an equally-or
        // more-constrained tier.
        if (is_accelerator(d.type) && severity_rank(d.level) >= severity_rank(PressureLevel::High) &&
            (!host_present || host_sev >= static_cast<std::uint32_t>(severity_rank(PressureLevel::Critical)))) {
            infeasible[i] = std::erase(d.responses, ResponseAction::RequestDemotion) > 0;
        }
        d.explanation = build_explanation(d);
        if (d.level == PressureLevel::Unknown) d.explanation += " [" + d.provider + " could not read it]";
        else if (retained_ids.contains(d.id)) d.explanation += " [retained; provider " + d.provider + " not fresh]";
    }

    // Aggregate: the highest level, and the weighted mean of the scores.
    PressureLevel worst = PressureLevel::Unknown;
    for (const auto& d : domains) if (severity_rank(d.level) > severity_rank(worst)) worst = d.level;
    double agg_score = 0.0, wsum = 0.0;
    for (std::size_t i = 0; i < domains.size(); ++i) {
        const DomainState& d = domains[i];
        double weight = 1.0;
        if (pol->aggregate.consider_hierarchy) {
            const auto rwi = pol->aggregate.role_weight.find(role_for(d.type));
            if (rwi != pol->aggregate.role_weight.end()) weight = rwi->second;
        }
        if (d.level == worst && severity_rank(d.level) > 0) weight *= pol->aggregate.bottleneck_penalty;
        if (d.available == 0 && severity_rank(d.level) >= severity_rank(PressureLevel::Critical)) weight *= pol->aggregate.reserve_exhaustion_penalty;
        if (infeasible[i]) weight *= pol->aggregate.response_feasibility_penalty;
        agg_score += d.score * weight; wsum += weight;
    }
    new_snap->aggregate_level = worst;
    // Weights may be as large as a double goes; a sum past that says nothing.
    new_snap->aggregate_score = wsum > 0.0 && std::isfinite(agg_score) && std::isfinite(wsum) ? clamp01(agg_score / wsum) : 0.0;
    new_snap->aggregate_explanation = "aggregate driven by max-severity domain";

    new_snap->domains = std::move(domains);
    new_snap->provider_health = std::move(health);
    new_snap->confidence = new_snap->partial_data || new_snap->stale_data ? Confidence::Medium : Confidence::High;
    new_snap->provenance = Provenance::RuntimeRegistration;

    const SnapshotDiff dd = diff_snapshots(*prev_snap, *new_snap);
    // A policy is replaced whole; its version number need not say so.
    const bool policy_replaced = refreshed_policy_ && !(*refreshed_policy_ == *pol);
    refreshed_policy_ = pol;
    if (policy_replaced) emit(PressureEventType::PolicyChanged, "policy " + pol->name + " version " + std::to_string(pol->version));
    for (const auto& hex : dd.budget_changed) {
        const auto id = PressureDomainId::from_hex(hex);
        if (const DomainState* d = id ? new_snap->find_domain(*id) : nullptr) {
            emit(PressureEventType::BudgetChanged, "budget changed: hard=" + std::to_string(d->budget.hard_capacity), d);
        }
    }
    for (const auto& id : dd.reserve_changed) {
        if (const DomainState* d = new_snap->find_domain(id)) {
            emit(PressureEventType::ReserveChanged, "reserves changed: " + std::to_string(d->budget.reserve_bytes()), d);
        }
    }
    if (dd.any() || policy_replaced) {
        ++generation_;
        { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.generation_changes; }
        emit(PressureEventType::GenerationChanged, "generation " + std::to_string(generation_));
    }
    new_snap->generation = generation_;

    for (const auto& ds : new_snap->domains) {
        const auto was = before.find(ds.id);
        const int from = was == before.end() ? severity_rank(PressureLevel::Unknown) : severity_rank(was->second->level);
        const int to = severity_rank(ds.level);
        // Between NORMAL and UNKNOWN there is no pressure to enter or leave.
        if (from == to || (from <= 0 && to <= 0)) continue;
        if (from <= 0) {
            emit(PressureEventType::PressureEntered, "entered " + std::string(to_string(ds.level)), &ds, severity_of(ds));
        } else if (to > from) {
            emit(PressureEventType::PressureEscalated, "escalated to " + std::string(to_string(ds.level)), &ds, severity_of(ds));
        } else if (ds.level == PressureLevel::Normal) {
            emit(PressureEventType::PressureRecovered, "recovered to NORMAL", &ds);
        } else {
            emit(PressureEventType::PressureRelieved, "relieved to " + std::string(to_string(ds.level)), &ds, severity_of(ds));
        }
    }

    for (const auto& ds : new_snap->domains) {
        for (const ResponseAction a : ds.responses) {
            if (a == ResponseAction::RequestReclaim) {
                { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.reclaim_requests; }
                emit(PressureEventType::ReclaimRequested, "reclaim requested", &ds, severity_of(ds));
            } else if (a == ResponseAction::RequestDemotion) {
                { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.demotion_requests; }
                emit(PressureEventType::DemotionRequested, "demotion requested", &ds, severity_of(ds));
            } else if (a == ResponseAction::ReduceAdmission || a == ResponseAction::RejectNewWork) {
                { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.backpressure_signals; }
                emit(PressureEventType::BackpressureIssued, "backpressure:" + std::string(to_string(a)), &ds, severity_of(ds));
            }
        }
    }

    for (auto& e : pending_events) {
        e.generation = generation_;
        const char* name = to_string(e.type);
        auto& classes = new_snap->events.classes;
        if (std::find(classes.begin(), classes.end(), name) == classes.end()) classes.emplace_back(name);
    }
    new_snap->events.count = static_cast<std::uint32_t>(pending_events.size());
    new_snap->events.dropped = static_cast<std::uint32_t>(std::min<std::uint64_t>(lost_events_.exchange(0), ~std::uint32_t{0}));

    {
        std::lock_guard<std::mutex> cl(current_mutex_);
        current_snapshot_ = new_snap;
        history_.push_back(new_snap);
        while (history_.size() > history_limit_) history_.pop_front();
    }

    const auto end_clock = std::chrono::steady_clock::now();
    { std::lock_guard<std::mutex> sl(stats_mutex_);
      stats_.refresh_latency_us = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(end_clock - start_clock).count());
      ++stats_.snapshots;
      stats_.observations += obs_count;
      stats_.stale_observations += stale_count; }

    // The snapshot is published; events go out with no runtime lock held, so
    // a callback may call back into the runtime (set_policy, refresh, admit).
    rl.unlock();

    std::uint64_t lost_total = 0;
    for (const auto& e : pending_events) {
        std::vector<std::shared_ptr<Subscription>> subs;
        {
            std::lock_guard<std::mutex> lk(registry_mutex_);
            // Subscriptions that were closed are dropped here, so the list does
            // not grow with every subscriber that ever existed.
            subscriptions_.erase(std::remove_if(subscriptions_.begin(), subscriptions_.end(),
                [](const std::shared_ptr<Subscription>& s) { return !s || s->closed(); }), subscriptions_.end());
            subs = subscriptions_;
        }
        for (auto& s : subs) {
            std::uint64_t lost = 0;
            s->push(e, &lost);
            lost_total += lost;
        }
    }
    if (lost_total != 0) {
        lost_events_ += lost_total;
        std::lock_guard<std::mutex> sl(stats_mutex_);
        stats_.event_dropped += lost_total;
    }

    return new_snap;
}

// ---------------------------------------------------------------- queries ---
// Counts the query and looks the domain up in the current snapshot, which
// `snap` keeps alive.
const DomainState* PressureRuntime::query(const PressureDomainId& id, std::shared_ptr<const Snapshot>& snap) const {
    { std::lock_guard<std::mutex> sl(stats_mutex_); ++stats_.query_count; }
    snap = current_snapshot();
    return snap->find_domain(id);
}

AdmissionHint PressureRuntime::admit(const PressureDomainId& id, std::uint64_t bytes) const {
    AdmissionHint h;
    h.requested_bytes = bytes;
    std::shared_ptr<const Snapshot> snap;
    const DomainState* ds = query(id, snap);
    if (!ds) {
        h.decision = AdmissionDecision::Defer;
        h.explanation = "domain unknown";
    } else {
        h.domain_level = ds->level;
        h.safe_bytes = admissible_bytes(*ds);
        h.reserve_available = ds->available >= ds->budget.admission_headroom;
        const bool fits = bytes <= h.safe_bytes;
        switch (ds->level) {
            case PressureLevel::Normal:
                h.decision = fits ? AdmissionDecision::Accept : AdmissionDecision::Defer;
                h.explanation = "domain NORMAL; request " + std::to_string(bytes) + " vs available " + std::to_string(ds->available);
                break;
            case PressureLevel::Elevated:
                h.decision = fits ? AdmissionDecision::AcceptWithCaution : AdmissionDecision::Defer;
                h.explanation = "domain ELEVATED; only cautious admission";
                break;
            case PressureLevel::High:
                h.decision = fits ? AdmissionDecision::AcceptWithCaution : AdmissionDecision::Defer;
                h.explanation = "domain HIGH; defer unless the request is small and headroom exists";
                break;
            case PressureLevel::Critical:
                h.decision = AdmissionDecision::Reject;
                h.explanation = "domain CRITICAL; reject new work";
                break;
            case PressureLevel::Exhausted:
                h.decision = AdmissionDecision::Reject;
                h.explanation = "domain EXHAUSTED; reject new work";
                break;
            case PressureLevel::Unknown:
                h.decision = AdmissionDecision::Defer;
                h.explanation = "domain UNKNOWN; defer";
                break;
        }
        if (ds->validity == Validity::Stale) {
            // The numbers were true once; nobody knows whether they still are.
            if (h.decision == AdmissionDecision::Accept) h.decision = AdmissionDecision::AcceptWithCaution;
            h.explanation += "; the data is stale";
        }
    }

    std::lock_guard<std::mutex> sl(stats_mutex_);
    if (h.decision == AdmissionDecision::Accept) ++stats_.admission_accept;
    else if (h.decision == AdmissionDecision::AcceptWithCaution) ++stats_.admission_caution;
    else if (h.decision == AdmissionDecision::Defer) ++stats_.admission_defer;
    else ++stats_.admission_reject;
    return h;
}

Backpressure PressureRuntime::backpressure(const PressureDomainId& id) const {
    Backpressure bp;
    bp.target = id;
    std::shared_ptr<const Snapshot> snap;
    const DomainState* ds = query(id, snap);
    if (!ds) return bp;
    bp.severity = ds->level;
    bp.confidence = ds->confidence;
    bp.generation = snap->generation;
    bp.issued_at_ms = snap->timestamp_ms;
    bp.expiry_ms = ds->timestamp_ms + 10 * 1000ULL;
    bp.target_role = role_for(ds->type);
    bp.reason = std::string(to_string(ds->type)) + " " + std::string(to_string(ds->level));
    bp.recommended_response = ds->responses.empty() ? ResponseAction::None : ds->responses.front();
    // Nothing is safe to allocate where admit() refuses everything.
    bp.max_new_allocation = admissible_bytes(*ds) > 0 ? ds->available / 4 : 0;
    bp.admission_reduction = (ds->level == PressureLevel::High) ? 0.5 :
                             (ds->level == PressureLevel::Critical) ? 0.8 :
                             (ds->level == PressureLevel::Exhausted) ? 1.0 : 0.0;
    return bp;
}

DomainResponse PressureRuntime::response_for(const PressureDomainId& id) const {
    DomainResponse dr;
    dr.domain = id;
    std::shared_ptr<const Snapshot> snap;
    const DomainState* ds = query(id, snap);
    if (!ds) return dr;
    dr.level = ds->level;
    dr.actions = ds->responses;
    dr.explanation = ds->explanation;
    // The policy bounds how much relief a single request may ask for.
    const std::uint64_t relief_cap = current_policy()->max_relief_bytes;
    for (const ResponseAction a : ds->responses) {
        if (a != ResponseAction::RequestReclaim && a != ResponseAction::RequestDemotion) continue;
        const bool reclaim = a == ResponseAction::RequestReclaim;
        ReliefRequest r;
        r.kind = reclaim ? ReliefRequest::Kind::Reclaim : ReliefRequest::Kind::Demotion;
        r.domain = id;
        r.urgency = ds->level;
        r.generation = snap->generation;
        r.confidence = ds->confidence;
        r.target_bytes = std::min(relief_bytes_for(r.kind, *ds), relief_cap);
        r.minimum_useful_relief = r.target_bytes / 2;
        r.reason = (reclaim ? "reclaim " : "demote ") + std::to_string(r.target_bytes) + " bytes";
        if (!reclaim) r.preferred_tier = DomainType::PinnedHostMemory;
        dr.requests.push_back(std::move(r));
    }
    if (!dr.requests.empty()) dr.relief = dr.requests.front();
    return dr;
}

std::string PressureRuntime::explain(const PressureDomainId& id) const {
    std::shared_ptr<const Snapshot> snap;
    const DomainState* ds = query(id, snap);
    return ds ? ds->explanation : "domain not present";
}

} // namespace memory_pressure
