#include <spine/Reactor.h>
#include "ProjectedGrid.h"
#include <gis/CoordinateMatrix.h>
#include <gis/CoordinateTransformation.h>
#include <gis/SpatialReference.h>
#include <grid-files/identification/GridDef.h>
#include <macgyver/Cache.h>
#include <macgyver/Exception.h>
#include <macgyver/Hash.h>
#include <macgyver/StringConversion.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <charconv>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <mutex>
#include <numbers>
#include <vector>

namespace SmartMet::Engine::Grid
{
namespace
{
// Projected coordinates by geometry, wrap, flip and spatial reference
constexpr std::size_t MiB = 1024 * 1024;
using Matrix = std::shared_ptr<const Fmi::CoordinateMatrix>;
struct MatrixBytes
{
  static std::size_t getSize(const Matrix& matrix)
  {
    return 2 * sizeof(double) * matrix->width() * matrix->height();
  }
};

// One budget for all geometries. Sharding would impose a smaller per-grid limit.
Fmi::Cache::Cache<std::size_t, Matrix, MatrixBytes, 1> coordinate_cache(defaultCoordinateMiB * MiB);

std::mutex preload_mutex;
std::vector<PreloadedGrid> preloaded_grids;

// Keep geographic axes separate on regular GRIB grids. The projected
// matrix is still shared unchanged with all contour consumers.
struct GeographicGrid
{
  std::size_t width;
  std::vector<double> lon, lat;
  T::Coordinate_svec nodes;

  GeographicGrid(int geometry, std::size_t nx, std::size_t ny) : width(nx)
  {
    if (Identification::gridDef.getRegularLatLonAxes(geometry, lon, lat) &&
        lon.size() == nx && lat.size() == ny)
      return;
    nodes = Identification::gridDef.getGridLatLonCoordinatesByGeometryId(geometry);
    if (!nodes || nodes->size() != nx * ny)
      width = 0;
  }

  T::Coordinate operator[](std::size_t i) const
  {
    return nodes ? (*nodes)[i] : T::Coordinate(lon[i % width], lat[i / width]);
  }
};

// The longitudes of the columns of a regular latitude-longitude grid made continuous and
// centred on the range -180...180, or nothing if the longitudes depend on the row. Grid
// definitions may for example start a global grid at 180 and continue from -179.875.
std::optional<std::vector<double>> column_longitudes(const GeographicGrid& theLatLons,
                                                     std::size_t theNX,
                                                     std::size_t theNY)
{
  auto modulo_difference = [](double theA, double theB)
  {
    double d = std::fmod(theA - theB, 360.0);
    if (d > 180)
      d -= 360;
    else if (d <= -180)
      d += 360;
    return d;
  };

  const std::size_t last_row = (theNY - 1) * theNX;
  for (std::size_t i : {std::size_t(0), theNX / 2, theNX - 1})
    if (std::abs(modulo_difference(theLatLons[i].x(), theLatLons[last_row + i].x())) > 1e-6)
      return {};

  std::vector<double> lons(theNX);
  lons[0] = theLatLons[0].x();
  for (std::size_t i = 1; i < theNX; i++)
    lons[i] = lons[i - 1] + modulo_difference(theLatLons[i].x(), theLatLons[i - 1].x());

  const double shift = 360 * std::round(0.5 * (lons[0] + lons[theNX - 1]) / 360);
  if (shift != 0)
    for (auto& lon : lons)
      lon -= shift;
  return lons;
}

// In Web Mercator x depends only on longitude and y only on latitude.
// Verify every node before projecting the two axes with the usual PROJ pipeline.
// Curvilinear grids and other projections retain the per-node transformation.
std::shared_ptr<const Fmi::CoordinateMatrix> mercator_axes(
    const GeographicGrid& ll,
    const GridLayout& values,
    std::vector<double> x,
    std::size_t identity,
    const Fmi::CoordinateTransformation& transform)
{
  const auto nx = values.nx;
  const auto ny = values.ny;
  if (values.global)
    x.push_back(x.front() + 360);
  const auto width = x.size();
  std::vector<double> y(ny);
  for (std::size_t j = 0; j < ny; ++j)
  {
    const auto row = (values.flipped ? ny - 1 - j : j) * nx;
    y[j] = ll[row].y();
    if (ll.nodes)
      for (std::size_t i = 0; i < nx; ++i)
        if (ll[row + i].y() != y[j] || ll[row + i].x() != ll[i].x())
          return {};
  }

  // Pad the shorter axis. Web Mercator transforms each ordinate independently.
  const auto count = std::max(width, static_cast<std::size_t>(ny));
  x.resize(count, 0);
  y.resize(count, 0);
  if (!transform.transform(x, y))
    return {};
  // PROJ wraps a half-cell-offset closing meridian back to the west.
  if (values.global && x[nx] < x[nx - 1])
    x[nx] += 2 * std::numbers::pi * 6378137.0;
  for (std::size_t i = 0; i < width; ++i)
    if (!std::isfinite(x[i]) || (i && x[i] <= x[i - 1]))
      return {};
  for (std::size_t j = 0; j < ny; ++j)
    if (!std::isfinite(y[j]))
      return {};

  std::vector<double> xx(width * ny);
  std::vector<double> yy(width * ny);
  for (std::size_t j = 0; j < ny; ++j)
  {
    std::copy_n(x.begin(), width, xx.begin() + j * width);
    std::fill_n(yy.begin() + j * width, width, y[j]);
  }
  Fmi::hash_combine(identity, transform.hashValue());
  return std::make_shared<Fmi::CoordinateMatrix>(
      width, ny, std::move(xx), std::move(yy), identity);
}

}  // namespace

Fmi::Cache::CacheStats projectedCoordinateStats()
{
  return coordinate_cache.statistics();
}

std::optional<GridLayout> gridLayout(int geometry)
{
  uint nx = 0;
  uint ny = 0;
  if (geometry <= 0 || !Identification::gridDef.getGridDimensionsByGeometryId(geometry, nx, ny) ||
      nx < 2 || ny < 2)
    return {};
  const GeographicGrid ll(geometry, nx, ny);
  if (!ll.width)
    return {};
  GridLayout ret{geometry, nx, ny, false, false};
  // Order the rows from south to north as in querydata
  const std::size_t mid = nx / 2;
  ret.flipped = (ll[mid].y() > ll[(ny - 1) * nx + mid].y());

  // A global grid needs a column repeating the first one to close the seam, unless
  // its last column already repeats the first meridian
  const auto lons = column_longitudes(ll, nx, ny);
  if (lons)
  {
    const double step = std::abs(((*lons)[nx - 1] - (*lons)[0]) / (nx - 1));
    const double width = std::abs((*lons)[nx - 1] - (*lons)[0]);
    ret.global = (step > 0 && std::abs(width + step - 360) < 0.5 * step);
  }

  return ret;
}

// ----------------------------------------------------------------------
/*!
 * \brief The coordinates of the values projected to the spatial reference
 *
 * The geographic coordinates of the grid are taken to be WGS84, as the grid
 * engine does.
 */
// ----------------------------------------------------------------------

std::shared_ptr<const Fmi::CoordinateMatrix> projectedCoordinates(
    const GridLayout& theValues,
    const Fmi::SpatialReference& theCRS)
{
  try
  {
    if (theValues.nx < 2 || theValues.ny < 2)
      throw Fmi::Exception(BCP, "Invalid native grid dimensions");
    auto key = Fmi::hash_value(theValues.geometry);
    Fmi::hash_combine(key, theValues.nx);
    Fmi::hash_combine(key, theValues.ny);
    Fmi::hash_combine(key, Fmi::hash_value(theValues.global));
    Fmi::hash_combine(key, Fmi::hash_value(theValues.flipped));
    Fmi::hash_combine(key, theCRS.hashValue());

    auto cached = coordinate_cache.find(key);
    if (cached)
      return *cached;

    // A cold viewport can ask for the same projection on many threads at once.
    static std::array<std::mutex, 64> projectionLocks;
    std::lock_guard guard(projectionLocks[key % projectionLocks.size()]);
    if (auto existing = coordinate_cache.find(key))
      return *existing;

    uint actualX = 0, actualY = 0;
    if (!Identification::gridDef.getGridDimensionsByGeometryId(theValues.geometry, actualX, actualY) ||
        actualX != theValues.nx || actualY != theValues.ny)
      throw Fmi::Exception(BCP, "Grid dimensions do not match geometry");
    const auto nx = theValues.nx;
    const auto ny = theValues.ny;
    const auto width = nx + (theValues.global ? 1 : 0);
    const GeographicGrid ll(theValues.geometry, nx, ny);
    if (!ll.width)
      throw Fmi::Exception(BCP, "Grid geometry coordinates do not match the values");
    const auto lons = column_longitudes(ll, nx, ny);
    Fmi::CoordinateTransformation transformation("WGS84", theCRS);
    // Give the contour engine a geometry identity independent of the field values.
    auto identity = Fmi::hash_value(std::string("WMS::GridNative"));
    Fmi::hash_combine(identity, Fmi::hash_value(theValues.geometry));
    Fmi::hash_combine(identity, Fmi::hash_value(theValues.global));
    Fmi::hash_combine(identity, Fmi::hash_value(theValues.flipped));
    if (lons && theCRS.getEPSG() == 3857)
    {
      if (auto projected = mercator_axes(ll, theValues, *lons, identity, transformation))
      {
        coordinate_cache.insert(key, projected);
        return projected;
      }
    }
    std::vector<double> x(width * ny);
    std::vector<double> y(width * ny);
    for (std::size_t j = 0; j < ny; j++)
    {
      const std::size_t row = (theValues.flipped ? ny - 1 - j : j) * nx;
      for (std::size_t i = 0; i < width; i++)
      {
        const std::size_t col = (i < nx ? i : 0);
        double lon = (lons ? (*lons)[col] : ll[row + col].x());
        if (i >= nx)
          lon += 360;
        x[j * width + i] = lon;
        y[j * width + i] = ll[row + col].y();
      }
    }

    auto coords = std::make_shared<Fmi::CoordinateMatrix>(
        width, ny, std::move(x), std::move(y), identity);
    coords->transform(transformation);

    coordinate_cache.insert(key, coords);
    return coords;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Failed to project native grid coordinates")
        .addParameter("Geometry", Fmi::to_string(theValues.geometry));
  }
}

std::vector<PreloadedGrid> preloadedGrids()
{
  std::lock_guard lock(preload_mutex);
  return preloaded_grids;
}

void initializeProjectedCoordinates(int maxMiB, const std::vector<std::string>& preload)
{
  if (maxMiB < 0 || static_cast<std::size_t>(maxMiB) > std::numeric_limits<std::size_t>::max() / MiB)
    throw std::invalid_argument("Invalid projected coordinate cache limit");
  const auto budget = maxMiB * MiB;
  std::lock_guard lock(preload_mutex);
  preloaded_grids.clear();
  coordinate_cache.resize(budget);
  if (!budget)
    return;

  // Prepare the highest-priority pairs first. Do not evict them while warming.
  for (const auto& pair : preload)
  {
    if (Spine::Reactor::isShuttingDown())
      break;

    try
    {
      int id = 0;
      const auto* end = pair.data() + pair.size();
      const auto [sep, error] = std::from_chars(pair.data(), end, id);
      if (error != std::errc{} || sep == end || *sep != ':' || sep + 1 == end)
        throw std::invalid_argument("Expected geometry:CRS");
      const auto layout = gridLayout(id);
      if (!layout)
        throw std::invalid_argument("Unknown grid geometry");
      const auto available = budget - coordinate_cache.size();
      if (layout->nx + layout->global > available / (2 * sizeof(double)) / layout->ny)
      {
        std::cerr << "Skipping projected grid " << pair << " (cache budget)" << std::endl;
        continue;
      }
      auto crs = std::make_shared<Fmi::SpatialReference>(std::string(sep + 1, end));
      auto coordinates = projectedCoordinates(*layout, *crs);
      preloaded_grids.push_back({coordinates, std::move(crs)});
    }
    catch (const std::exception& e)
    {
      std::cerr << "Cannot warm projected grid " << pair << " (" << e.what() << ")" << std::endl;
    }
  }
}
}  // namespace SmartMet::Engine::Grid
