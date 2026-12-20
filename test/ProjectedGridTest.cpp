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
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, 1U);

  auto other = projectedCoordinates(*grid, Fmi::SpatialReference("EPSG:4326"));
  BOOST_CHECK(other != first);
  BOOST_CHECK_NE(other->hashValue(), first->hashValue());
  auto again = gridLayout(5100);
  BOOST_REQUIRE(again);
  BOOST_CHECK(projectedCoordinates(*again, web) == first);
  auto invalid = *grid;
  --invalid.nx;
  BOOST_CHECK_THROW(projectedCoordinates(invalid, web), Fmi::Exception);
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, 2U);

  auto reversed = *grid;
  reversed.flipped = !grid->flipped;
  auto flipped = projectedCoordinates(reversed, web);
  BOOST_CHECK(flipped != first);
  BOOST_CHECK_EQUAL(flipped->y(0, 0), first->y(0, first->height() - 1));
  BOOST_CHECK_EQUAL(projectedCoordinateStats().inserts, 3U);
}
