#pragma once
#include <macgyver/CacheStats.h>
#include <memory>
#include <optional>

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
Fmi::Cache::CacheStats projectedCoordinateStats();
}  // namespace SmartMet::Engine::Grid
