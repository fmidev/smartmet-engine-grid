# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

The **Grid Engine** (`smartmet-engine-grid`) is a SmartMet Server engine that provides plugins access to grid-based meteorological data (GRIB1/GRIB2/NetCDF/QueryData). It embeds three server components — Content Server, Data Server, and Query Server — which can also run remotely via CORBA or HTTP.

## Build commands

```bash
make                # Build grid.so shared library
make clean          # Clean build artifacts (removes doc/html/)
make format         # Run clang-format (NOTE: .clang-format has DisableFormat: true)
make install        # Install to $(PREFIX)/share/smartmet/engines/ and headers to $(includedir)/smartmet/engines/grid/
make rpm            # Build RPM package
make configtest     # Validate test config with cfgvalidate
make doc            # Generate Doxygen HTML documentation in doc/html/
```

`make test` runs the Boost.Test programs in `test/`. `DataEventTest` checks the data events against an in-memory content server. `EngineTest` needs no Redis: it registers a smartmet-test-data GRIB file in CSV files of a "file" content source, writes an engine configuration based on the smartmet-library-grid-files-test configuration and checks the engine services against values read by grid-files. The test fixtures (test configs, Redis dump, `smartmet-grid-test-config-creator`) that this and the plugin grid tests use come from the `smartmet-library-grid-files-test` package, built from `testdata/` in grid-files. The Redis dump predates the `library/test/` parameter definitions: its pal/ec content has FMI ids (e.g. 153 T-K) that the current configuration no longer derives from the same GRIB messages (1000000004 Temperature).

Full developer documentation: `docs/developer-guide.md`.

CORBA support can be disabled: edit the Makefile and set `CORBA = disabled`.

## Architecture

### Three embedded servers

The engine wraps three service layers from the `grid-content` library, all configured via `cfg/grid-engine.conf`:

- **Content Server** — tracks what grid data exists (producers, generations, files, content records). Primary storage is Redis; content is cached locally in memory with periodic swap for lock-free reads (`contentSwapEnabled`). Supports multiple content sources with different Redis table prefixes.
- **Data Server** — fetches actual grid values from files. Can be local (memory-mapped files) or remote (CORBA). Has its own uncompressed grid cache (memory or filesystem-backed).
- **Query Server** — executes data queries using content metadata + data server. Supports Lua scripting for custom parameter functions, parameter mappings/aliases, unit conversions, and per-thread content caches.

### Source files

All source is in `grid/`:

| File | Role |
|------|------|
| `Engine.h/cpp` (~4700 LOC) | Main engine class — initialization, configuration parsing, server wiring, parameter mapping management, query execution, cache management |
| `Browser.h/cpp` (~4100 LOC) | Web-based admin browser (used by grid-admin plugin) for inspecting content/data/query server state |
| `MetaData.h` | Structs for producer/generation/geometry/parameter metadata exposed to plugins |
| `DataEvent.h/cpp` | Data listener API: turns content server events into added/updated/removed generation events for plugins |
| `ParameterDetails.h/cpp` | Parameter detail resolution (producer, geometry, level, forecast type) |
| `MappingDetails.h/cpp` | Wraps `QueryServer::ParameterMapping` with time information |

### Key dependencies

- `grid-files` — low-level grid file I/O, coordinate conversions, memory mapping, value cache
- `grid-content` — Content/Data/Query Server implementations (Redis, CORBA, HTTP, PostgreSQL, cache, memory)
- `spine` — SmartMet Server framework (engine base class, HTTP, reactor, config)
- `macgyver`, `gis` — utilities, DEM/land cover

### Configuration system

The main config file (`cfg/grid-engine.conf`) uses libconfig JSON-like syntax with SmartMet extensions:

- `@include` / `@ifdef` for external config files and environment variables
- `%(DIR)` expands to the config file's directory
- `$(VAR)` expands environment variables (e.g., `$SMARTMET_ENV_FILE`, `$REDIS_CONTENT_SERVER_PRIMARY_ADDRESS`)

Configuration subdirectories under `cfg/`:
- `lua/` — Lua functions for parameter computation (basic, interpolation, conversion, ensemble, newbase)
- `parameter/` — CSV mapping files (FMI, newbase, NetCDF parameter name mappings)
- `newbase/` — producer mapping configs for newbase compatibility
- `alias/` — parameter name/function aliases

Many config files are hot-reloadable at runtime without server restart. The main config file is re-checked every 30 s, but only `enabled` (disable only), the logs, the browser settings and the data-server clean-up settings are applied at runtime; everything else needs a restart.

## CI

CircleCI builds RPMs on RHEL 8 and RHEL 10 using `ci-build deps` and `ci-build rpm` in `fmidev/smartmet-cibase-{8,10}` Docker images, then runs the tests (`ci-build testprep`, `ci-build test`).
