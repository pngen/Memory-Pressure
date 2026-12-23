#include "memory_pressure/serialize.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace memory_pressure {

namespace {

Json str(const char* s) { return Json(s ? s : ""); }

// read(): one JSON value into a field.  False when the value has the wrong
// type, does not fit, or is a name nobody knows; nothing is replaced by a
// default in that case.
bool read(const Json& v, bool& out) {
    const auto b = v.as_bool();
    if (b) out = *b;
    return b.has_value();
}
bool read(const Json& v, double& out) {
    const auto d = v.as_number();
    if (!d || !std::isfinite(*d)) return false;
    out = *d;
    return true;
}
bool read(const Json& v, std::uint64_t& out) {
    const auto u = v.as_uint64();
    if (u) out = *u;
    return u.has_value();
}
bool read(const Json& v, std::uint32_t& out) {
    const auto u = v.as_uint64();
    if (!u || *u > (std::numeric_limits<std::uint32_t>::max)()) return false;
    out = static_cast<std::uint32_t>(*u);
    return true;
}
bool read(const Json& v, int& out) {
    const auto i = v.as_int64();
    if (!i || *i < (std::numeric_limits<int>::min)() || *i > (std::numeric_limits<int>::max)()) return false;
    out = static_cast<int>(*i);
    return true;
}
bool read(const Json& v, std::string& out) {
    auto s = v.as_string();
    if (s) out = std::move(*s);
    return s.has_value();
}

template <class T>
bool read_name(const Json& v, T& out, std::optional<T> (*from_string)(std::string_view)) {
    const auto s = v.as_string();
    const auto parsed = s ? from_string(*s) : std::nullopt;
    if (parsed) out = *parsed;
    return parsed.has_value();
}
bool read(const Json& v, DomainType& out) { return read_name<DomainType>(v, out, [](std::string_view s) { return domain_type_from_string(s); }); }
bool read(const Json& v, PressureLevel& out) { return read_name<PressureLevel>(v, out, [](std::string_view s) { return pressure_level_from_string(s); }); }
bool read(const Json& v, Confidence& out) { return read_name<Confidence>(v, out, [](std::string_view s) { return confidence_from_string(s); }); }
bool read(const Json& v, Provenance& out) { return read_name<Provenance>(v, out, [](std::string_view s) { return provenance_from_string(s); }); }
bool read(const Json& v, Validity& out) { return read_name<Validity>(v, out, [](std::string_view s) { return validity_from_string(s); }); }
bool read(const Json& v, TrendDirection& out) { return read_name<TrendDirection>(v, out, [](std::string_view s) { return trend_from_string(s); }); }
bool read(const Json& v, ReserveKind& out) { return read_name<ReserveKind>(v, out, [](std::string_view s) { return reserve_kind_from_string(s); }); }
bool read(const Json& v, ResponseAction& out) { return read_name<ResponseAction>(v, out, [](std::string_view s) { return response_action_from_string(s); }); }
bool read(const Json& v, ProviderStatus& out) { return read_name<ProviderStatus>(v, out, [](std::string_view s) { return provider_status_from_string(s); }); }
bool read(const Json& v, PressureDomainId& out) {
    const auto s = v.as_string();
    const auto id = s ? PressureDomainId::from_hex(*s) : std::nullopt;
    if (id) out = *id;
    return id.has_value();
}
bool read(const Json& v, Budget& out) {
    auto b = budget_from_json(v);
    if (b) out = std::move(*b);
    return b.has_value();
}
template <class T>
bool read(const Json& v, std::optional<T>& out) {
    T value{};
    if (!read(v, value)) return false;
    out = std::move(value);
    return true;
}
template <class T>
bool read(const Json& v, std::vector<T>& out) {
    if (!v.is_array()) return false;
    for (const auto& item : v.array_items()) {
        T value{};
        if (!read(item, value)) return false;
        out.push_back(std::move(value));
    }
    return true;
}
template <class T>
bool read(const Json& v, std::map<std::string, T>& out) {
    if (!v.is_object()) return false;
    for (const auto& [name, item] : v.object_items()) if (!read(item, out[name])) return false;
    return true;
}

// Reads the members of one object.  A member that is absent keeps the default
// of its field; one that is present has to be readable.
class Members {
public:
    explicit Members(const Json& j) : j_(j), ok_(j.is_object()) {}
    template <class T>
    Members& operator()(const char* key, T& out) {
        const Json* v = j_.find(key);
        if (v && !read(*v, out)) ok_ = false;
        return *this;
    }
    template <class T>
    Members& required(const char* key, T& out) {
        if (!j_.has(key)) ok_ = false;
        return (*this)(key, out);
    }
    Members& schema(std::int64_t expected) {
        const Json* v = j_.find("schema");
        if (!v || v->as_int64() != expected) ok_ = false;
        return *this;
    }
    bool ok() const noexcept { return ok_; }

private:
    const Json& j_;
    bool ok_;
};

} // anonymous namespace

// ------------------------------------------------------------- policy -------
Json policy_to_json(const PressurePolicy& p) {
    Json r = Json::object();
    r["schema"] = Json(kPolicySchemaVersion);
    r["version"] = Json(static_cast<std::uint64_t>(p.version));
    r["name"] = Json(p.name);

    Json th = Json::object();
    th["normal_exit"] = Json(p.thresholds.normal_exit);
    th["elevated_enter"] = Json(p.thresholds.elevated_enter);
    th["elevated_exit"] = Json(p.thresholds.elevated_exit);
    th["high_enter"] = Json(p.thresholds.high_enter);
    th["high_exit"] = Json(p.thresholds.high_exit);
    th["critical_enter"] = Json(p.thresholds.critical_enter);
    th["critical_exit"] = Json(p.thresholds.critical_exit);
    th["exhausted_enter"] = Json(p.thresholds.exhausted_enter);
    th["exhausted_exit"] = Json(p.thresholds.exhausted_exit);
    r["thresholds"] = std::move(th);

    Json hs = Json::object();
    hs["min_dwell_observations"] = Json(static_cast<std::uint64_t>(p.hysteresis.min_dwell_observations));
    hs["min_dwell_duration_ms"] = Json(p.hysteresis.min_dwell_duration_ms);
    hs["escalation_delay_ms"] = Json(p.hysteresis.escalation_delay_ms);
    hs["recovery_delay_ms"] = Json(p.hysteresis.recovery_delay_ms);
    hs["immediate_emergency_escalation"] = Json(p.hysteresis.immediate_emergency_escalation);
    hs["max_debounce_observations"] = Json(static_cast<std::uint64_t>(p.hysteresis.max_debounce_observations));
    r["hysteresis"] = std::move(hs);

    Json w = Json::object();
    w["utilization"] = Json(p.weights.utilization);
    w["free_deficit"] = Json(p.weights.free_deficit);
    w["reserve_deficit"] = Json(p.weights.reserve_deficit);
    w["growth_rate"] = Json(p.weights.growth_rate);
    w["allocation_failure"] = Json(p.weights.allocation_failure);
    w["fragmentation"] = Json(p.weights.fragmentation);
    w["reclaimable_deficit"] = Json(p.weights.reclaimable_deficit);
    w["confidence_penalty"] = Json(p.weights.confidence_penalty);
    w["stale_penalty"] = Json(p.weights.stale_penalty);
    r["weights"] = std::move(w);

    Json agg = Json::object();
    agg["consider_hierarchy"] = Json(p.aggregate.consider_hierarchy);
    Json rw = Json::object();
    for (const auto& [role, val] : p.aggregate.role_weight) rw[to_string(role)] = Json(val);
    agg["role_weight"] = std::move(rw);
    agg["bottleneck_penalty"] = Json(p.aggregate.bottleneck_penalty);
    agg["reserve_exhaustion_penalty"] = Json(p.aggregate.reserve_exhaustion_penalty);
    agg["response_feasibility_penalty"] = Json(p.aggregate.response_feasibility_penalty);
    r["aggregate"] = std::move(agg);

    Json fresh = Json::object();
    fresh["default_max_age_us"] = Json(static_cast<std::uint64_t>(p.freshness.default_max_age_us));
    Json per = Json::object();
    for (const auto& [k, v] : p.freshness.per_provider_max_age_us) per[k] = Json(static_cast<std::uint64_t>(v));
    fresh["per_provider_max_age_us"] = std::move(per);
    r["freshness"] = std::move(fresh);

    Json rules = Json::array();
    for (const auto& rule : p.response_rules) {
        Json rr = Json::object();
        rr["level"] = str(to_string(rule.level));
        Json acts = Json::array();
        for (const auto a : rule.actions) acts.push_back(str(to_string(a)));
        rr["actions"] = std::move(acts);
        rules.push_back(std::move(rr));
    }
    r["response_rules"] = std::move(rules);
    r["max_queued_events"] = Json(static_cast<std::uint64_t>(p.max_queued_events));
    r["max_relief_bytes"] = Json(static_cast<std::uint64_t>(p.max_relief_bytes));
    return r;
}

std::optional<PressurePolicy> policy_from_json(const Json& j) {
    PressurePolicy p;
    Members m(j);
    m.schema(kPolicySchemaVersion).required("version", p.version)("name", p.name)
        ("max_queued_events", p.max_queued_events)("max_relief_bytes", p.max_relief_bytes);
    if (!m.ok()) return std::nullopt;

    const Json* th = j.find("thresholds");
    if (!th) return std::nullopt;
    Members t(*th);
    t.required("normal_exit", p.thresholds.normal_exit)
        .required("elevated_enter", p.thresholds.elevated_enter).required("elevated_exit", p.thresholds.elevated_exit)
        .required("high_enter", p.thresholds.high_enter).required("high_exit", p.thresholds.high_exit)
        .required("critical_enter", p.thresholds.critical_enter).required("critical_exit", p.thresholds.critical_exit)
        .required("exhausted_enter", p.thresholds.exhausted_enter).required("exhausted_exit", p.thresholds.exhausted_exit);
    if (!t.ok()) return std::nullopt;

    if (const Json* v = j.find("hysteresis")) {
        Members h(*v);
        h("min_dwell_observations", p.hysteresis.min_dwell_observations)("min_dwell_duration_ms", p.hysteresis.min_dwell_duration_ms)
            ("escalation_delay_ms", p.hysteresis.escalation_delay_ms)("recovery_delay_ms", p.hysteresis.recovery_delay_ms)
            ("immediate_emergency_escalation", p.hysteresis.immediate_emergency_escalation)
            ("max_debounce_observations", p.hysteresis.max_debounce_observations);
        if (!h.ok()) return std::nullopt;
    }

    if (const Json* v = j.find("weights")) {
        Members w(*v);
        w("utilization", p.weights.utilization)("free_deficit", p.weights.free_deficit)("reserve_deficit", p.weights.reserve_deficit)
            ("growth_rate", p.weights.growth_rate)("allocation_failure", p.weights.allocation_failure)
            ("fragmentation", p.weights.fragmentation)("reclaimable_deficit", p.weights.reclaimable_deficit)
            ("confidence_penalty", p.weights.confidence_penalty)("stale_penalty", p.weights.stale_penalty);
        if (!w.ok()) return std::nullopt;
    }

    if (const Json* v = j.find("aggregate")) {
        std::map<std::string, double> roles;
        Members a(*v);
        a("consider_hierarchy", p.aggregate.consider_hierarchy)("role_weight", roles)
            ("bottleneck_penalty", p.aggregate.bottleneck_penalty)
            ("reserve_exhaustion_penalty", p.aggregate.reserve_exhaustion_penalty)
            ("response_feasibility_penalty", p.aggregate.response_feasibility_penalty);
        if (!a.ok()) return std::nullopt;
        for (const auto& [name, weight] : roles) {
            const auto role = tier_role_from_string(name);
            if (!role) return std::nullopt;
            p.aggregate.role_weight[*role] = weight;
        }
    }

    if (const Json* v = j.find("freshness")) {
        Members f(*v);
        f("default_max_age_us", p.freshness.default_max_age_us)("per_provider_max_age_us", p.freshness.per_provider_max_age_us);
        if (!f.ok()) return std::nullopt;
    }

    if (const Json* rules = j.find("response_rules")) {
        if (!rules->is_array()) return std::nullopt;
        for (const auto& rr : rules->array_items()) {
            ResponseRule rule;
            Members m_rule(rr);
            m_rule.required("level", rule.level)("actions", rule.actions);
            if (!m_rule.ok()) return std::nullopt;
            p.response_rules.push_back(std::move(rule));
        }
    }

    if (validate_policy(p)) return std::nullopt;
    return p;
}

std::string PressurePolicy::revision() const {
    char hash[17];
    std::snprintf(hash, sizeof(hash), "%016llx",
                  static_cast<unsigned long long>(PressureDomainId::fnv1a(json_dump(policy_to_json(*this)))));
    return name + "@" + std::to_string(version) + "-" + hash;
}

// ------------------------------------------------------------- budget -------
Json budget_to_json(const Budget& b) {
    Json r = Json::object();
    r["version"] = Json(static_cast<std::uint64_t>(b.version));
    r["hard_capacity"] = Json(static_cast<std::uint64_t>(b.hard_capacity));
    if (b.soft_capacity) r["soft_capacity"] = Json(static_cast<std::uint64_t>(*b.soft_capacity));
    r["emergency_reserve_bytes"] = Json(static_cast<std::uint64_t>(b.emergency_reserve_bytes));
    r["minimum_free_reserve"] = Json(static_cast<std::uint64_t>(b.minimum_free_reserve));
    r["reclaim_target"] = Json(static_cast<std::uint64_t>(b.reclaim_target));
    r["demotion_target"] = Json(static_cast<std::uint64_t>(b.demotion_target));
    r["admission_headroom"] = Json(static_cast<std::uint64_t>(b.admission_headroom));
    r["owner"] = Json(b.owner);
    Json res = Json::array();
    for (const auto& rv : b.reserves) {
        Json rr = Json::object();
        rr["kind"] = str(to_string(rv.kind));
        rr["name"] = Json(rv.name);
        rr["bytes"] = Json(static_cast<std::uint64_t>(rv.bytes));
        res.push_back(std::move(rr));
    }
    r["reserves"] = std::move(res);
    return r;
}

std::optional<Budget> budget_from_json(const Json& j) {
    Budget b;
    Members m(j);
    m.required("hard_capacity", b.hard_capacity)("soft_capacity", b.soft_capacity)
        ("emergency_reserve_bytes", b.emergency_reserve_bytes)("minimum_free_reserve", b.minimum_free_reserve)
        ("reclaim_target", b.reclaim_target)("demotion_target", b.demotion_target)
        ("admission_headroom", b.admission_headroom)("owner", b.owner)("version", b.version);
    if (!m.ok()) return std::nullopt;
    if (const Json* res = j.find("reserves")) {
        if (!res->is_array()) return std::nullopt;
        for (const auto& rv : res->array_items()) {
            Reserve r;
            Members m_reserve(rv);
            m_reserve("kind", r.kind)("name", r.name).required("bytes", r.bytes);
            if (!m_reserve.ok()) return std::nullopt;
            b.reserves.push_back(std::move(r));
        }
    }
    if (validate_budget(b)) return std::nullopt;
    return b;
}
// --------------------------------------------------------------- observation --
Json observation_to_json(const DomainObservation& o) {
    Json r = Json::object();
    r["id"] = Json(o.id.to_hex());
    r["type"] = str(to_string(o.type));
    r["provider"] = Json(o.provider);
    r["native_resource_id"] = Json(o.native_resource_id);
    r["total_capacity"] = Json(static_cast<std::uint64_t>(o.total_capacity));
    r["committed"] = Json(static_cast<std::uint64_t>(o.committed));
    r["resident"] = Json(static_cast<std::uint64_t>(o.resident));
    if (o.reclaimable) r["reclaimable"] = Json(static_cast<std::uint64_t>(*o.reclaimable));
    r["unavailable"] = Json(static_cast<std::uint64_t>(o.unavailable));
    r["available"] = Json(static_cast<std::uint64_t>(o.available));
    if (o.usable_capacity) r["usable_capacity"] = Json(static_cast<std::uint64_t>(*o.usable_capacity));
    if (o.reserved) r["reserved"] = Json(static_cast<std::uint64_t>(*o.reserved));
    r["confidence"] = str(to_string(o.confidence));
    r["provenance"] = str(to_string(o.provenance));
    r["validity"] = str(to_string(o.validity));
    r["observed_at_ms"] = Json(static_cast<std::uint64_t>(o.observed_at_ms));
    r["allocation_failures"] = Json(static_cast<std::int64_t>(o.allocation_failures));
    r["growth_bytes_per_s"] = Json(o.growth_bytes_per_s);
    r["detail"] = Json(o.detail);
    return r;
}

std::optional<DomainObservation> observation_from_json(const Json& j) {
    DomainObservation o;
    Members m(j);
    m.required("id", o.id)("type", o.type)("provider", o.provider)("native_resource_id", o.native_resource_id)
        ("total_capacity", o.total_capacity)("committed", o.committed)("resident", o.resident)
        ("reclaimable", o.reclaimable)("unavailable", o.unavailable)("available", o.available)
        ("usable_capacity", o.usable_capacity)("reserved", o.reserved)
        ("confidence", o.confidence)("provenance", o.provenance)("validity", o.validity)
        ("observed_at_ms", o.observed_at_ms)("allocation_failures", o.allocation_failures)
        ("growth_bytes_per_s", o.growth_bytes_per_s)("detail", o.detail);
    if (!m.ok()) return std::nullopt;
    return o;
}

Json domain_state_to_json(const DomainState& d) {
    Json r = Json::object();
    r["id"] = Json(d.id.to_hex());
    r["type"] = str(to_string(d.type));
    r["provider"] = Json(d.provider);
    r["native_resource_id"] = Json(d.native_resource_id);
    r["budget"] = budget_to_json(d.budget);
    r["governed"] = Json(d.governed);
    r["total_capacity"] = Json(static_cast<std::uint64_t>(d.total_capacity));
    r["usable_capacity"] = Json(static_cast<std::uint64_t>(d.usable_capacity));
    r["reserved_bytes"] = Json(static_cast<std::uint64_t>(d.reserved_bytes));
    r["committed"] = Json(static_cast<std::uint64_t>(d.committed));
    r["resident"] = Json(static_cast<std::uint64_t>(d.resident));
    r["available"] = Json(static_cast<std::uint64_t>(d.available));
    r["reclaimable"] = Json(static_cast<std::uint64_t>(d.reclaimable));
    r["utilization"] = Json(d.utilization);
    r["level"] = str(to_string(d.level));
    r["previous_level"] = str(to_string(d.previous_level));
    r["in_hysteresis_hold"] = Json(d.in_hysteresis_hold);
    r["level_hold_observations"] = Json(static_cast<std::uint64_t>(d.level_hold_observations));
    r["score"] = Json(d.score);
    r["utilization_component"] = Json(d.utilization_component);
    r["free_deficit_component"] = Json(d.free_deficit_component);
    r["reserve_deficit_component"] = Json(d.reserve_deficit_component);
    r["growth_component"] = Json(d.growth_component);
    r["allocation_failure_component"] = Json(d.allocation_failure_component);
    r["stigma"] = Json(d.stigma);
    r["trend"] = str(to_string(d.trend));
    r["trend_rate"] = Json(d.trend_rate);
    r["trend_confidence"] = Json(d.trend_confidence);
    r["trend_window_samples"] = Json(static_cast<std::uint64_t>(d.trend_window_samples));
    r["confidence"] = str(to_string(d.confidence));
    r["provenance"] = str(to_string(d.provenance));
    r["validity"] = str(to_string(d.validity));
    r["timestamp_ms"] = Json(static_cast<std::uint64_t>(d.timestamp_ms));
    r["explanation"] = Json(d.explanation);
    r["entered_level_at_ms"] = Json(static_cast<std::uint64_t>(d.entered_level_at_ms));
    r["peak_level"] = Json(static_cast<std::uint64_t>(d.peak_level));
    Json resp = Json::array();
    for (const auto& a : d.responses) resp.push_back(str(to_string(a)));
    r["responses"] = std::move(resp);
    return r;
}

static std::optional<DomainState> domain_state_from_json(const Json& j) {
    DomainState d;
    Members m(j);
    m.required("id", d.id)("type", d.type)("provider", d.provider)("native_resource_id", d.native_resource_id)
        ("budget", d.budget)("governed", d.governed)
        ("total_capacity", d.total_capacity)("usable_capacity", d.usable_capacity)("reserved_bytes", d.reserved_bytes)
        ("committed", d.committed)("resident", d.resident)("available", d.available)("reclaimable", d.reclaimable)
        ("utilization", d.utilization)("level", d.level)("previous_level", d.previous_level)
        ("in_hysteresis_hold", d.in_hysteresis_hold)("level_hold_observations", d.level_hold_observations)
        ("score", d.score)("utilization_component", d.utilization_component)
        ("free_deficit_component", d.free_deficit_component)("reserve_deficit_component", d.reserve_deficit_component)
        ("growth_component", d.growth_component)("allocation_failure_component", d.allocation_failure_component)
        ("stigma", d.stigma)("trend", d.trend)("trend_rate", d.trend_rate)("trend_confidence", d.trend_confidence)
        ("trend_window_samples", d.trend_window_samples)
        ("confidence", d.confidence)("provenance", d.provenance)("validity", d.validity)
        ("timestamp_ms", d.timestamp_ms)("explanation", d.explanation)
        ("entered_level_at_ms", d.entered_level_at_ms)("peak_level", d.peak_level)("responses", d.responses);
    if (!m.ok()) return std::nullopt;
    return d;
}

Json snapshot_to_json(const Snapshot& s) {
    Json r = Json::object();
    r["schema"] = Json(kSnapshotSchemaVersion);
    r["id"] = Json(static_cast<std::uint64_t>(s.id));
    r["generation"] = Json(static_cast<std::uint64_t>(s.generation));
    r["timestamp_ms"] = Json(static_cast<std::uint64_t>(s.timestamp_ms));
    r["policy_version"] = Json(static_cast<std::uint64_t>(s.policy_version));
    r["policy_name"] = Json(s.policy_name);
    r["aggregate_level"] = str(to_string(s.aggregate_level));
    r["aggregate_score"] = Json(s.aggregate_score);
    r["aggregate_explanation"] = Json(s.aggregate_explanation);
    r["stale_data"] = Json(s.stale_data);
    r["partial_data"] = Json(s.partial_data);
    r["confidence"] = str(to_string(s.confidence));
    r["provenance"] = str(to_string(s.provenance));
    Json warnings = Json::array();
    for (const auto& w : s.warnings) warnings.push_back(Json(w));
    r["warnings"] = std::move(warnings);
    Json health = Json::object();
    for (const auto& [k, v] : s.provider_health) health[k] = str(to_string(v));
    r["provider_health"] = std::move(health);
    Json domains = Json::array();
    for (const auto& d : s.domains) domains.push_back(domain_state_to_json(d));
    r["domains"] = std::move(domains);
    Json ev = Json::object();
    Json classes = Json::array();
    for (const auto& c : s.events.classes) classes.push_back(Json(c));
    ev["classes"] = std::move(classes);
    ev["count"] = Json(static_cast<std::uint64_t>(s.events.count));
    ev["dropped"] = Json(static_cast<std::uint64_t>(s.events.dropped));
    r["events"] = std::move(ev);
    return r;
}

std::optional<Snapshot> snapshot_from_json(const Json& j) {
    Snapshot s;
    Members m(j);
    m.schema(kSnapshotSchemaVersion)("id", s.id)("generation", s.generation)("timestamp_ms", s.timestamp_ms)
        ("policy_version", s.policy_version)("policy_name", s.policy_name)
        ("aggregate_level", s.aggregate_level)("aggregate_score", s.aggregate_score)
        ("aggregate_explanation", s.aggregate_explanation)
        ("stale_data", s.stale_data)("partial_data", s.partial_data)
        ("confidence", s.confidence)("provenance", s.provenance)
        ("warnings", s.warnings)("provider_health", s.provider_health);
    if (!m.ok()) return std::nullopt;
    if (const Json* v = j.find("domains")) {
        if (!v->is_array()) return std::nullopt;
        std::unordered_set<PressureDomainId, PressureDomainIdHash> seen;
        for (const auto& dv : v->array_items()) {
            auto d = domain_state_from_json(dv);
            if (!d || !seen.insert(d->id).second) return std::nullopt;
            s.domains.push_back(std::move(*d));
        }
    }
    if (const Json* v = j.find("events")) {
        Members e(*v);
        e("classes", s.events.classes)("count", s.events.count)("dropped", s.events.dropped);
        if (!e.ok()) return std::nullopt;
    }
    return s;
}

Json event_to_json(const PressureEvent& e) {
    Json r = Json::object();
    r["schema"] = Json(kEventSchemaVersion);
    r["id"] = Json(static_cast<std::uint64_t>(e.id));
    r["type"] = str(to_string(e.type));
    r["generation"] = Json(static_cast<std::uint64_t>(e.generation));
    r["timestamp_ms"] = Json(static_cast<std::uint64_t>(e.timestamp_ms));
    if (e.domain) r["domain"] = Json(e.domain->to_hex());
    if (e.domain_type) r["domain_type"] = str(to_string(*e.domain_type));
    r["detail"] = Json(e.detail);
    r["severity_rank"] = Json(static_cast<std::uint64_t>(e.severity_rank));
    return r;
}

Json stats_to_json(const RuntimeStats& s) {
    Json r = Json::object();
    r["observations"] = Json(static_cast<std::uint64_t>(s.observations));
    r["snapshots"] = Json(static_cast<std::uint64_t>(s.snapshots));
    r["pressure_transitions"] = Json(static_cast<std::uint64_t>(s.pressure_transitions));
    r["provider_failures"] = Json(static_cast<std::uint64_t>(s.provider_failures));
    r["stale_observations"] = Json(static_cast<std::uint64_t>(s.stale_observations));
    r["admission_accept"] = Json(static_cast<std::uint64_t>(s.admission_accept));
    r["admission_caution"] = Json(static_cast<std::uint64_t>(s.admission_caution));
    r["admission_defer"] = Json(static_cast<std::uint64_t>(s.admission_defer));
    r["admission_reject"] = Json(static_cast<std::uint64_t>(s.admission_reject));
    r["backpressure_signals"] = Json(static_cast<std::uint64_t>(s.backpressure_signals));
    r["reclaim_requests"] = Json(static_cast<std::uint64_t>(s.reclaim_requests));
    r["demotion_requests"] = Json(static_cast<std::uint64_t>(s.demotion_requests));
    r["event_dropped"] = Json(static_cast<std::uint64_t>(s.event_dropped));
    r["policy_changes"] = Json(static_cast<std::uint64_t>(s.policy_changes));
    r["generation_changes"] = Json(static_cast<std::uint64_t>(s.generation_changes));
    r["refresh_latency_us"] = Json(static_cast<std::uint64_t>(s.refresh_latency_us));
    r["query_count"] = Json(static_cast<std::uint64_t>(s.query_count));
    return r;
}

Json trace_to_json(const PressureTrace& t) {
    Json r = Json::object();
    r["schema"] = Json(kTraceSchemaVersion);
    r["policy_version"] = Json(static_cast<std::uint64_t>(t.policy_version));
    Json frames = Json::array();
    for (const auto& f : t.frames) {
        Json ff = Json::object();
        ff["timestamp_ms"] = Json(static_cast<std::uint64_t>(f.timestamp_ms));
        Json obs = Json::array();
        for (const auto& o : f.observations) obs.push_back(observation_to_json(o));
        ff["observations"] = std::move(obs);
        Json ph = Json::object();
        for (const auto& [k, v] : f.provider_health) ph[k] = str(to_string(v));
        ff["provider_health"] = std::move(ph);
        frames.push_back(std::move(ff));
    }
    r["frames"] = std::move(frames);
    return r;
}

std::optional<PressureTrace> trace_from_json(const Json& j) {
    PressureTrace t;
    Members m(j);
    m.schema(kTraceSchemaVersion)("policy_version", t.policy_version);
    const Json* frames = j.find("frames");
    if (!m.ok() || !frames || !frames->is_array()) return std::nullopt;
    for (const auto& f : frames->array_items()) {
        TraceFrame fr;
        Members mf(f);
        mf.required("timestamp_ms", fr.timestamp_ms)("provider_health", fr.provider_health);
        if (!mf.ok()) return std::nullopt;
        if (const Json* v = f.find("observations")) {
            if (!v->is_array()) return std::nullopt;
            for (const auto& ov : v->array_items()) {
                auto o = observation_from_json(ov);
                if (!o) return std::nullopt;
                fr.observations.push_back(std::move(*o));
            }
        }
        t.frames.push_back(std::move(fr));
    }
    return t;
}

} // namespace memory_pressure

