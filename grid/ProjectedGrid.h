#pragma once
#include <macgyver/CacheStats.h>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Fmi
{
class CoordinateMatrix;
class SpatialReference;
}

namespace SmartMet::Engine::Grid
{
// Native south-to-north rows. A global grid adds a closing column.
struct GridLayout
{
  int geometry;
  std::size_t nx;
  std::size_t ny;
  bool global;
  bool flipped;
};

std::optional<GridLayout> gridLayout(int geometry);
std::shared_ptr<const Fmi::CoordinateMatrix> projectedCoordinates(
    const GridLayout& layout, const Fmi::SpatialReference& crs);
// Startup only. Budget covers retained XY payload, not caller-held handles.
inline constexpr int defaultCoordinateMiB = 512;
void initializeProjectedCoordinates(int maxMiB, const std::vector<std::string>& preload);
// Startup consumers may reuse successful projections without pinning cached matrices.
struct PreloadedGrid
{
  std::weak_ptr<const Fmi::CoordinateMatrix> coordinates;
  std::shared_ptr<const Fmi::SpatialReference> crs;
};
std::vector<PreloadedGrid> preloadedGrids();
Fmi::Cache::CacheStats projectedCoordinateStats();
}  // namespace SmartMet::Engine::Grid
