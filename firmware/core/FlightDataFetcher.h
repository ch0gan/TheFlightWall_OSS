#pragma once

#include <Arduino.h>
#include <vector>
#include "interfaces/BaseStateVectorFetcher.h"
#include "interfaces/BaseFlightFetcher.h"
#include "models/StateVector.h"
#include "models/FlightInfo.h"
#include "utils/CallsignUtils.h"
#include "utils/LruCache.h"

class FlightDataFetcher
{
public:
    FlightDataFetcher(BaseStateVectorFetcher *openSkyState,
                      BaseStateVectorFetcher *fr24State,
                      BaseFlightFetcher *aeroApi,
                      BaseFlightFetcher *adsbdb,
                      BaseStateVectorFetcher *adsbLolState);

    // Fetches according to the current tracking mode in g_settings, applies
    // filters, caps to maxFlights, and enriches with friendly names + metrics.
    // `ok` distinguishes a genuine "0 flights overhead" (ok=true, returns 0) from
    // a failed fetch (ok=false) — callers must not blank the display on failure.
    //
    // The StateVector buffer the modes fill is scratch and stays inside: it used
    // to be a leading out-parameter that every caller had to declare and none
    // ever read. It remains a local inside fetchFlights (not a member), so the
    // allocation pattern is exactly what it was -- this narrows the interface,
    // it does not retain heap between cycles.
    size_t fetchFlights(std::vector<FlightInfo> &outFlights, bool &ok);

    /**
     * The source that ACTUALLY produced the last flights, for /api/status.
     *
     * A literal, never freed and never null: every value is a string constant.
     */
    const char *lastActiveSource() const { return _lastSource; }

    WatchBandCounts lastFr24WatchBandCounts() const { return _lastFr24WatchBandCounts; }
    bool fr24WatchBandCountsValid() const { return _fr24WatchBandCountsValid; }

    // Nearest in-range candidate seen in the most recent state-vector fetch.
    // NaN means no eligible aircraft was found in the source query radius.
    double nearestWatchDistanceKm() const { return _nearestWatchDistanceKm; }
    const std::vector<StateVector> &radarStates() const { return _radarStates; }

private:
    // Wall-clock a single fetch cycle may spend on NETWORK enrichment before it stops
    // opening new connections and renders what it already has.
    //
    // Load-bearing against the 120s loop watchdog, not a tuning nicety. One cycle can
    // make 1 + 2*maxFlights connections (OpenSky, then adsbdb + hexdb per flight). On a
    // degraded link each costs a 5s connect timeout plus up to a 15s handshake, so at
    // maxFlights=8 the worst case is ~320s of blocking inside ONE loop() iteration. The
    // watchdog fires at 120s and the wall reboots. That is arithmetic, not bad luck, and
    // it was captured exactly that way in a coredump: loopTask parked in
    // sys_arch_sem_wait <- lwip_select <- start_ssl_client(hostname="hexdb.io").
    //
    // 45s leaves room for OpenSky's own worst case (~20s) inside the same 120s budget.
    // Overrunning is NOT a failure: enrichment is best-effort by design, so an
    // un-enriched flight still renders with its callsign and airline logo
    // (applyLocalIdentity is local and free) and picks up its route on a later cycle
    // once the cache fills.
    static const unsigned long kEnrichBudgetMs = 45000;

    BaseStateVectorFetcher *_openSkyState;
    BaseStateVectorFetcher *_fr24State;
    BaseFlightFetcher *_aeroApi;
    BaseFlightFetcher *_adsbdb;
    // Keyless source (adsb.lol).
    BaseStateVectorFetcher *_adsbLolState;

    // Start of the current fetch cycle, for kEnrichBudgetMs. Set in fetchFlights().
    unsigned long _cycleStartMs = 0;

    double _nearestWatchDistanceKm = NAN;
    std::vector<StateVector> _radarStates;
    WatchBandCounts _lastFr24WatchBandCounts;
    bool _fr24WatchBandCountsValid = false;
    // "none" until a fetch succeeds, so the UI can say "unknown" rather than
    // assert a source the device has not actually used yet.
    const char *_lastSource = "none";

    // Unsigned subtraction, deliberately: it stays correct across the ~49.7-day millis()
    // wrap, where a naive `millis() >= deadline` would not.
    bool withinEnrichBudget() const
    {
        return (millis() - _cycleStartMs) < kEnrichBudgetMs;
    }

    // Per-leg enrichment cache (keyed by callsign, ICAO24 only as a defensive
    // fallback — see enrichmentCacheKey()). Static flight data (route/airline/
    // aircraft) rarely changes during a pass, so caching it avoids re-querying
    // the provider every fetch cycle.
    //
    // The cached FlightInfo also carries airframe-scoped fields (aircraft_code,
    // fetched by ICAO24 — see AdsbdbFetcher::fetchFlightInfo) alongside the
    // leg-scoped route/airline, riding along on the leg key. Accepted trade-off:
    // two airframes sharing a generic callsign within one TTL can cross-serve
    // aircraft type, and the airframe half re-fetches on every callsign change —
    // both preferable to serving a wrong route.
    struct CacheEntry
    {
        FlightInfo info;
        bool valid;
        unsigned long ts;
    };
    LruCache<String, CacheEntry> _cache{64};

    BaseFlightFetcher *activeFetcher();
    // Position source per g_settings.positionSource (mirrors activeFetcher()).
    BaseStateVectorFetcher *activeStateFetcher();
    /** Which of the state fetchers a pointer is, by identity. See the .cpp. */
    const char *sourceNameOf(const BaseStateVectorFetcher *src) const;
    // Cache key is derived internally from (callsign, icao24) via enrichmentCacheKey()
    // — the single canonical policy shared by both tracking modes; callers pass their
    // identity fields and do not compute a key themselves.
    //
    // allowNetwork=false serves the cache only and never opens a connection — how the
    // enrichment budget is enforced. The cache is still consulted because a hit is free
    // and costs no time we are trying to protect.
    bool getEnriched(const String &callsign, const String &icao24,
                     FlightInfo &out, bool allowNetwork);

    size_t fetchAreaMode(std::vector<StateVector> &outStates,
                         std::vector<FlightInfo> &outFlights,
                         bool &ok);
    // The Area-mode pipeline for a given state source and query radius.
    // fetchAreaMode picks the source and radius, then calls this.
    size_t fetchAreaModeWith(BaseStateVectorFetcher *src,
                             double sourceRadiusKm,
                             std::vector<StateVector> &outStates,
                             std::vector<FlightInfo> &outFlights,
                             bool &ok);
    size_t fetchFlightsMode(std::vector<FlightInfo> &outFlights, bool &ok);
    // Fills out.lat/lon from the local table, else adsbdb (budgeted, misses remembered).
    void resolveAirport(const String &iata, AirportInfo &out);

    void applyLocalIdentity(const String &callsign, FlightInfo &info);
    bool passesAirlineAllowList(const FlightInfo &info);
    // The ignore list, checked against the same three operator fields.
    bool isAirlineDenied(const FlightInfo &info);

    // Single source of truth for is_cargo/is_private plus the hideCargo and
    // airline-allow-list filters — the POSITIVE-signal design documented at its
    // definition. `callsign` is the raw broadcast-style identifier tested for
    // registration shape (s.callsign in Area mode).
    // Returns false when the flight should be dropped.
    bool classifyAndFilter(FlightInfo &info, const String &callsign);
};
