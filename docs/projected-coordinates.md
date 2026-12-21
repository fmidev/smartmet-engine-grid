# Native grid coordinates

Include `<engines/grid/ProjectedGrid.h>` and use the Grid module after grid definitions are initialized.

```cpp
namespace Grid = SmartMet::Engine::Grid;
auto layout = Grid::gridLayout(geometryId);
if (layout)
{
  auto coordinates = Grid::projectedCoordinates(*layout, crs);
  // Match south-to-north rows and the optional closing column in the data.
}
```

All consumers of this loaded module share immutable full matrices. The geometry ID must identify a stable definition. Restart when reassigning the same ID to different coordinates. The key combines the geometry ID, dimensions, seam, row order and spatial reference hash. It excludes producer, generation, parameter, time, zoom and tile. A striped lock and second lookup serialize identical cold requests. Cache statistics appear under Grid::projected_coordinates. Contending callers may register a miss and a hit when they recheck.

## Memory and startup

The optional block below belongs inside `smartmet.engine.grid`. This example warms the geometry and spatial reference used by the local GeoWeb replay. Replace it with the most requested pairs at your site, in descending priority.

```libconfig
projectedCoordinates :
{
  maxMiB = 128;
  preload = [ "5100:EPSG:3857" ];
};
```

The default limit is 512 MiB and the default list is empty. Zero disables retention and warming. Negative limits are invalid. The limit covers cached X and Y arrays at 16 × (nx + global) × ny bytes. The cache's size and maxsize statistics now report bytes. Hits, misses, inserts and evictions remain counts. A single CLOCK shard makes the entire budget available to every grid. Projection happens outside the cache lock.

During initialization, after loading grid definitions, the engine processes the configured list synchronously. Each string starts with a numeric geometry ID and a colon followed by a spatial reference. For example, use `[ "5100:EPSG:3857", "5100:EPSG:4326" ]` for two projections. Invalid entries and pairs that do not fit remaining capacity are logged and skipped. The list is an operator selection, with no usage tracking or persisted request history. Review it after traffic patterns change. Coordinate preparation never reads forecast values or starts a forecast worker.

After initialization, `Grid::preloadedGrids()` returns a snapshot of the
successful entries. Each has a weak matrix reference and the spatial reference
used to project it. Check the weak reference before use. Reading the snapshot
never projects a missing grid or prolongs the life of an evicted matrix.

WMS uses the snapshot at startup to prepare Contour-engine coordinate analysis
for these same pairs. No extra list is required. The Grid byte budget covers
the projected XY arrays only. Allow additional process memory for analysis in
Contour-engine. The analysis holds two cell masks and two double arrays of
row bounds. Its cache has its own eviction policy.

Warmed matrices are eligible for normal eviction. Choose enough space for the combined active set, including less frequent projections. A single matrix larger than the limit can still be returned to its caller, but repeated requests will recompute it. Process RSS also includes input coordinates, temporary projection arrays, metadata, allocator overhead and any evicted handles still in use.

Build against GIS headers providing the row-major CoordinateMatrix constructor with explicit identity (native-grid-tiles 1ae2072). Use the projected-coordinates WMS consumer at 290ca582. The old WMS matrix identity prefix is preserved for downstream contour hashes.
