# Selective native grid preloading

The integration branch supports one optional local producer per engine. Add the
following block inside smartmet.engine.grid to warm selected forecast fields.
Use identifiers from the local content server.

```conf
forecastPreload : {
  producer = "ecmwf_maailma_pinta.grib";
  fields = ["5100:153", "5100:161"];
  maxMiB = 32;
  resumeDelay = 100;   # optional, milliseconds
};
```

A missing or zero maxMiB disables the subscription. A positive budget requires
a local data server, a producer and a nonempty field list. Each string matches
a decimal geometry ID and FMI parameter ID separated by a colon. All matching
levels, lead times and ensemble members are eligible in file order until the
pass reaches the limits below. The budget counts native float payloads and
does not bound total process memory. Projected coordinates have an independent
budget. Restart the engine to change the selection.

The engine subscribes during initialization and releases the subscription
before clearing listeners at shutdown. Build with matching Grid-content,
Grid-files and Spine integration headers and libraries. Rebuild consumers of
Engine.h after changing the engine layout.

## Custom subscriptions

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

## Foreground priority

The worker waits before each metadata page and selected field while Spine
reports active HTTP requests. This covers the complete handler lifetime,
including contouring and rendering. With no Reactor, standalone processing
continues normally. Direct library calls outside HandlerView are not counted.

By default preloading resumes as soon as the server is idle. resumeDelay
requires that many milliseconds of quiet after observed requests before more
work starts. A custom subscription passes the same as a nonnegative duration
after the completion callback, for example
`Preloader sub(engine, producer, limit, select, {}, 100ms);`
with `std::chrono_literals`. A pass starts
immediately on an idle server. Within a pass, the worker restarts the delay
when it observes an active request or a change in the completed request
counter. This catches short requests between polls. The interval starts
at detection, which can be after an in-flight decode. Health checks also
count and can postpone work indefinitely. Destroy the subscription before
the Reactor.

Only the background thread polls, every 25 ms while busy. Shutdown and
replacement of a generation can interrupt the wait. The worker checks the
cache after waiting, so a field already supplied by an interactive request
does not need decoding again. There is no forced progress during sustained
traffic. All HTTP handlers count, including unrelated ones. Never wait for
the completion callback inside a request handler.

This is cooperative admission control. A request can arrive just after the
idle check or during a decode. In-flight decodes finish normally. A short
pause between a pan and zoom can admit work that overlaps the next action.
No foreground request waits on the preloader queue. A request for a field
being decoded may wait for its shared value in grid-files.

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
ranking or CPU-based admission controller. Validate those policies with
production traffic before enabling this in a service.
