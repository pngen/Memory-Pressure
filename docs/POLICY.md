# Policy

The **pressure policy** is the versioned configuration that drives the whole interpretation stage: thresholds, hysteresis, scoring weights, aggregation, provider freshness, and response rules. It is defined in `memory_pressure/policy.h` as plain immutable data, validated before publication, and referenced by version on every snapshot.

## PressurePolicy

```cpp
struct PressurePolicy {
    std::uint64_t version = 1;
    std::string name = "default";
    Thresholds thresholds;
    HysteresisConfig hysteresis;
    ScoreWeights weights;
    AggregateConfig aggregate;
    FreshnessConfig freshness;
    std::vector<ResponseRule> response_rules;
    std::uint64_t max_queued_events = 4096;
    std::uint64_t max_relief_bytes = (std::numeric_limits<std::uint64_t>::max)();
};
```

| Field | Default | Meaning |
|-------|---------|---------|
| `version` | 1 | policy version (referenced by snapshots). |
| `name` | `default` | human-readable name. |
| `thresholds` | see THRESHOLDS.md | utilization level boundaries. |
| `hysteresis` | see HYSTERESIS.md | debounce configuration. |
| `weights` | see below | normalized score weights. |
| `aggregate` | see below | cross-domain aggregation configuration. |
| `freshness` | see below | provider freshness bounds. |
| `response_rules` | High / Critical / Exhausted | level-to-action rules; the first rule for a level counts. |
| `max_queued_events` | 4096 | bound on the event queue of each subscription. |
| `max_relief_bytes` | `uint64_t max` | bound on relief requests. |

`revision()` returns `<name>@<version>-<hash>`; the hash covers every setting. `operator==` compares every field.

## Scoring weights

`ScoreWeights` controls the weighted composite score. All values must be finite and non-negative (enforced by `validate_policy`):

| Field | Default | Component normalized in `[0,1]` |
|-------|---------|------------------------------------|
| `utilization` | 1.0 | committed / usable |
| `free_deficit` | 1.0 | 1 - free_fraction |
| `reserve_deficit` | 1.0 | reserve deficit fraction |
| `growth_rate` | 0.5 | positive trend confidence |
| `allocation_failure` | 2.0 | min(1, failures / 5) |
| `fragmentation` | 0.25 | fragmentation (reserved for future use) |
| `reclaimable_deficit` | 0.5 | reclaimable deficit |
| `confidence_penalty` | 0.5 | confidence-derived penalty |
| `stale_penalty` | 0.75 | validity-derived penalty |

### How the score is computed

`score_domain(...)` (implemented in `core.cpp`) normalizes each component to `[0,1]`, applies the weights as a weighted average, and clamps the result to `[0,1]`:

```text
value = clamp01( sum(weight_i * component_i) / sum(weight_i) )
```

Confidence and validity penalties are feed into the same weighted-mean formula. The penalty schedules are:

| `Confidence` | penalty |
|---------------|---------|
| `Authoritative` | 0.0 |
| `High` | 0.15 |
| `Medium` | 0.40 |
| `Low` | 0.65 |
| `Unknown` | 1.0 |

| `Validity` | penalty |
|-------------|---------|
| `Valid` | 0.0 |
| `Stale` | 0.85 |
| `Partial` | 0.35 |
| `Failed` | 1.0 |
| `Unavailable` | 1.0 |

Per-component values are exposed on `PressureScore` (and on `DomainState`) so a consumer can inspect which component drove the score.

## Aggregation

`AggregateConfig` controls how per-domain results combine into the snapshot aggregate:

| Field | Default | Meaning |
|-------|---------|---------|
| `consider_hierarchy` | true | apply `role_weight`. |
| `role_weight` | (empty) | role multiplier map over `TierRole`; default 1.0 for absent roles. |
| `bottleneck_penalty` | 1.0 | weight factor of the domains at the highest level above `Normal`. |
| `reserve_exhaustion_penalty` | 1.25 | weight factor of a `Critical` or `Exhausted` domain with nothing available. |
| `response_feasibility_penalty` | 0.75 | weight factor of a domain whose demotion was removed as infeasible. |

`aggregate_level` is the max severity rank over present domains; `aggregate_score` is the weighted average of per-domain scores, with the product of these factors as the weight of a domain (see PRESSURE_MODEL.md). The role-weight map is serialized as a JSON object keyed by `TierRole` name (e.g. `ROOT`, `ACCELERATOR`, `STAGING`, `PERSISTENT`, `BUFFER`).

## Provider freshness

`FreshnessConfig` bounds how long a provider's data is considered fresh:

| Field | Default | Meaning |
|-------|---------|---------|
| `default_max_age_us` | 10,000,000 (10 s) | default freshness bound in microseconds. |
| `per_provider_max_age_us` | (empty) | per-provider name -> bound overrides. A key without `:` also covers the providers of that kind: `storage` covers `storage:<path>`. |

A provider that exceeds its freshness bound is treated as `stale`; the snapshot sets `stale_data` and the runtime retains previously observed domains as stale rather than deleting them (see ARCHITECTURE.md).

## Response rules

A `ResponseRule` maps a `PressureLevel` to a list of `ResponseAction`s. The default policy installs three rules:

| Level | Actions |
|-------|---------|
| `High` | `Warn`, `RequestReclaim` |
| `Critical` | `RequestDemotion`, `RequestReclaim`, `ReduceAdmission`, `Throttle` |
| `Exhausted` | `EmergencyStopGrowth`, `RequestReclaim`, `RequestDemotion`, `RejectNewWork` |

These are recommendations. A level without a rule gets the built-in actions (see PRESSURE_MODEL.md), and the cross-tier policy can strip `RequestDemotion` (CROSS_TIER.md). `max_relief_bytes` caps the relief the runtime will request.

## Atomic replacement

`PressureRuntime::set_policy(PressurePolicy)` applies a policy **atomically**:

1. `validate_policy(p)` runs first. On failure it returns the problem description and leaves the previous policy in place -- an invalid policy is never published.
2. On success, the per-domain `HysteresisState` instances adopt the new hysteresis config (under `refresh_mutex_`); each domain keeps its resolved level, and a pending transition starts over.
3. The new policy is swapped into `policy_` as `shared_ptr<const PressurePolicy>`.
4. `stats_.policy_changes` is bumped.

Because the policy is an immutable shared pointer, concurrent readers see either the old or the new policy, never a partially-constructed one. The next `refresh()` compares it with the policy it used before and, when any setting differs, emits `PolicyChanged` and raises the generation.

## Validation

`validate_policy(const PressurePolicy&)` returns `std::nullopt` when valid, else the first problem. It enforces:

- All `Thresholds` values are finite and in `[0,1]`.
- The `Thresholds` ordering is non-decreasing (THRESHOLDS.md).
- All `ScoreWeights`, the aggregate factors and the role weights are finite and non-negative.
- `max_queued_events` > 0.
- `min_dwell_observations` > 0.

The default policy (`default_policy()`) is `version 1`, `name = "default"`, with the three response rules above and `max_relief_bytes = uint64_t max`.