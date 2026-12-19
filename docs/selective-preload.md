# Selective native grid preloading (prototype)

The Grid-engine subscription is opt-in. It requires the generation listeners on
the precontouring branch and matching grid-content and grid-files libraries
with the local value cache identity API (tested with c64025c and 68dd789a).
Build and run against the same headers and libraries. It adds no configuration
keys. No subscription exists until a consumer constructs a Preloader.

A consumer such as WMS keeps one subscription for a local producer. This example
uses the global test GRIB's FMI identifiers. Supply a deployment-specific
predicate using parameter, geometry, level, ensemble member and forecast lead
time. A demand model can provide an immutable snapshot for that predicate.

```cpp
using SmartMet::Engine::Grid::Preloader;
Preloader subscription(
    gridEngine, "ecmwf_maailma_pinta.grib", 32ULL * 1024 * 1024,
    [](const auto&, const auto& field) {
      return field.mGeometryId == 5100 &&
             (field.mFmiParameterId == 153 || field.mFmiParameterId == 161);
    });
```

The listener only queues notifications. One worker per subscription scans
ready generations, including the initial replay, in file/message order. A newer
run supersedes an older pass between messages. Updates of the same generation
coalesce into a follow-up pass. An in-progress decode can finish. Destruction
unsubscribes and joins the worker. Destroy the subscription before the engine,
and keep callback state alive until destruction returns. Do not destroy the
subscription from its worker. Linux workers request nice level 10.

The byte budget covers native float payloads of selected messages per pass,
including existing hits. The worker also limits one pass to a quarter of the
configured cache bytes and slots. Temporary vectors, decoded cache overhead,
mapped file pages and coordinates are additional. There is no global quota
across subscriptions or runs. Eviction still follows the underlying cache
policy. The optional completion callback reports selected payload bytes,
hits, newly cached fields, decoded but uncached fields, errors and supersession.
A cache identity is checked before and after each load. Simple packing may
produce no retained entry. Filter for expensive cacheable GRIB messages.
Remote data servers are unsupported.

This path neither interpolates data nor constructs contours. Projection caches
belong to WMS. The benchmark separately calls GridNative::coordinates on a
known global grid for the projected-coordinate alternative. In a deployment,
derive the geometry and row direction from the actual grid.

Remaining limitations include concurrent demand racing speculative decoding,
cache eviction of popular fields, and replaying several historical generations
before the latest is known. There is no request-history collector, adaptive
ranking or load-based admission controller. Validate those policies with
production traffic before enabling this in a service.
