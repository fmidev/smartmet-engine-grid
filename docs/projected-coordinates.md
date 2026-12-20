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

The cache uses the previous native WMS capacity of 100 entries. It is demand populated and independent of decoded values. No generation callbacks, preload worker or forecast subscription are needed. Eviction or process restart can require a new projection. The capacity counts matrices rather than bytes. Budget 16 × (nx + global) × ny bytes per matrix plus overhead. Callers retaining handles can keep evicted matrices alive. No spatial interpolation is performed.

Build against GIS headers providing the row-major CoordinateMatrix constructor with explicit identity (native-grid-tiles 1ae2072). The WMS consumer requires this version of Grid to be loaded. The old WMS matrix identity prefix is preserved for downstream contour hashes.
