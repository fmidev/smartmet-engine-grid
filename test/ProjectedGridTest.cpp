#define BOOST_TEST_MODULE ProjectedGridTest
#include <boost/test/included/unit_test.hpp>
#include "TestCommon.h"
#include "grid/ProjectedGrid.h"
#include <gis/CoordinateMatrix.h>
#include <gis/SpatialReference.h>
#include <grid-files/identification/GridDef.h>
#include <future>
#include <vector>

using namespace GridTest;
using namespace SmartMet::Engine::Grid;

BOOST_AUTO_TEST_CASE(share_native_projection, *fixtures({CONFIG}))
{
  requireFixture(CONFIG);
  SmartMet::Identification::gridDef.init(CONFIG);
  const auto initialInserts = projectedCoordinateStats().inserts;
  auto grid = gridLayout(5100);
  BOOST_REQUIRE(grid);
  const Fmi::SpatialReference web("EPSG:3857");
  using Matrix = std::shared_ptr<const Fmi::CoordinateMatrix>;
  std::vector<std::future<Matrix>> requests;
  for (int i = 0; i < 16; ++i)
    requests.emplace_back(std::async(std::launch::async, [grid] {
      return projectedCoordinates(*grid, Fmi::SpatialReference("EPSG:3857"));
    }));
  auto first = requests.front().get();
  BOOST_REQUIRE(first);
  for (unsigned i = 1; i < requests.size(); ++i)
    BOOST_CHECK(requests[i].get() == first);
  BOOST_CHECK_EQUAL(first->width(), grid->nx + grid->global);
  BOOST_CHECK_EQUAL(first->height(), grid->ny);
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, initialInserts + 1U);

  auto other = projectedCoordinates(*grid, Fmi::SpatialReference("EPSG:4326"));
  BOOST_CHECK(other != first);
  BOOST_CHECK_NE(other->hashValue(), first->hashValue());
  auto again = gridLayout(5100);
  BOOST_REQUIRE(again);
  BOOST_CHECK(projectedCoordinates(*again, web) == first);
  auto invalid = *grid;
  --invalid.nx;
  BOOST_CHECK_THROW(projectedCoordinates(invalid, web), Fmi::Exception);
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, initialInserts + 2U);

  auto reversed = *grid;
  reversed.flipped = !grid->flipped;
  auto flipped = projectedCoordinates(reversed, web);
  BOOST_CHECK(flipped != first);
  BOOST_CHECK_EQUAL(flipped->y(0, 0), first->y(0, first->height() - 1));
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, initialInserts + 3U);
}

BOOST_AUTO_TEST_CASE(byte_budget_and_warmup, *fixtures({CONFIG}))
{
  requireFixture(CONFIG);
  SmartMet::Identification::gridDef.init(CONFIG);
  auto grid = gridLayout(5100);
  BOOST_REQUIRE(grid);
  const Fmi::SpatialReference web("EPSG:3857");
  const auto bytes = 2 * sizeof(double) * (grid->nx + grid->global) * grid->ny;
  BOOST_CHECK_THROW(initializeProjectedCoordinates(-1, {}), std::invalid_argument);
  initializeProjectedCoordinates(0, {"5100:EPSG:3857"});
  BOOST_CHECK_EQUAL(projectedCoordinateStats().size, 0U);
  BOOST_CHECK(preloadedGrids().empty());
  auto before = projectedCoordinateStats();
  initializeProjectedCoordinates(64, {"bad", "5100:EPSG:3857", "5100:EPSG:4326"});
  auto ready = projectedCoordinateStats();
  BOOST_CHECK_EQUAL(ready.maxsize, 64U * 1024 * 1024);
  BOOST_CHECK_EQUAL(ready.size, bytes);
  BOOST_CHECK_EQUAL(ready.inserts, before.inserts + 1);
  auto warmed = preloadedGrids();
  BOOST_REQUIRE_EQUAL(warmed.size(), 1U);
  BOOST_REQUIRE(warmed.front().crs);
  BOOST_CHECK_EQUAL(warmed.front().crs->hashValue(), web.hashValue());
  auto retained = projectedCoordinates(*grid, web);
  BOOST_CHECK(warmed.front().coordinates.lock() == retained);
  BOOST_CHECK_EQUAL(projectedCoordinateStats().hits, ready.hits + 1);
  auto other = projectedCoordinates(*grid, Fmi::SpatialReference("EPSG:4326"));
  auto swapped = projectedCoordinateStats();
  BOOST_CHECK_EQUAL(swapped.evictions, ready.evictions + 1);
  BOOST_CHECK_EQUAL(swapped.size, bytes);
  BOOST_CHECK_EQUAL(retained->height(), grid->ny);

  retained.reset();
  BOOST_CHECK(warmed.front().coordinates.expired());
  initializeProjectedCoordinates(1, {});
  BOOST_CHECK(preloadedGrids().empty());
  BOOST_CHECK_EQUAL(projectedCoordinateStats().size, 0U);
  auto uncached = projectedCoordinates(*grid, web);
  BOOST_CHECK_EQUAL(uncached->height(), grid->ny);
  BOOST_CHECK_EQUAL(projectedCoordinateStats().size, 0U);
  initializeProjectedCoordinates(defaultCoordinateMiB, {});
}

BOOST_AUTO_TEST_CASE(regular_axes_match_native_nodes, *fixtures({CONFIG}))
{
  auto& definitions = SmartMet::Identification::gridDef;
  definitions.init(CONFIG);
  std::vector<double> x, y;
  for (int id : {5100, 5101, 5102, 5103})
  {
    BOOST_REQUIRE(definitions.getRegularLatLonAxes(id, x, y));
    auto nodes = definitions.getGridLatLonCoordinatesByGeometryId(id);
    BOOST_REQUIRE(nodes);
    BOOST_REQUIRE_EQUAL(nodes->size(), x.size() * y.size());
    for (std::size_t j = 0; j < y.size(); ++j)
      for (std::size_t i = 0; i < x.size(); ++i)
      {
        const auto& node = (*nodes)[j * x.size() + i];
        if (node.x() != x[i] || node.y() != y[j])
          BOOST_FAIL("Axis mismatch for " << id << " at " << i << "," << j);
      }
  }
  BOOST_CHECK(!definitions.getRegularLatLonAxes(5201, x, y));
  BOOST_CHECK(!definitions.getRegularLatLonAxes(5900, x, y));
  BOOST_REQUIRE(gridLayout(5201));
}
