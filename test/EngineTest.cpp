// Tests for the grid engine without Redis.
//
// The engine supports a "file" content source: an in-memory content server loaded from CSV files.
// The test registers smartmet-test-data GRIB files in such CSV files (one content record per
// message, as filesys2smartmet does), writes an engine configuration based on the
// smartmet-library-grid-files-test configuration, initializes the engine and checks its services
// against values read from the GRIB files directly.

#define BOOST_TEST_MODULE EngineTest
#include <boost/test/included/unit_test.hpp>
#include <grid-content/contentServer/cache/CacheImplementation.h>
#include <grid-content/contentServer/definition/ContentInfo.h>
#include <grid-content/contentServer/definition/FileInfo.h>
#include <grid-content/contentServer/definition/GenerationInfo.h>
#include <grid-content/contentServer/definition/GeometryInfo.h>
#include <grid-content/contentServer/definition/ProducerInfo.h>
#include <grid-content/dataServer/definition/ServiceInterface.h>
#include <grid-content/dataServer/implementation/ServiceImplementation.h>
#include <grid-content/queryServer/definition/QueryConfigurator.h>
#include <grid-content/sessionManagement/definition/SessionInfo.h>
#include <grid-files/common/GeneralFunctions.h>
#include <grid-files/grid/GridFile.h>
#include <grid-files/grid/Message.h>
#include <grid-files/identification/GridDef.h>
#include <boost/algorithm/string/replace.hpp>
#include <grid-content/queryServer/definition/ParameterMapping.h>
#include <grid-content/queryServer/definition/ParameterValues.h>
#include <grid-content/queryServer/definition/Query.h>
#include <grid-content/queryServer/definition/QueryParameter.h>
#include <grid-files/common/AttributeList.h>
#include <grid-files/common/Typedefs.h>
#include <grid-files/grid/GridValue.h>
#include <grid-files/grid/GridValueList.h>
#include <grid-files/grid/Typedefs.h>
#include <spine/HTTP.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include "TestCommon.h"
#include "grid/Engine.h"

using namespace SmartMet;
using namespace GridTest;

namespace
{
const std::string PAL = testData("grib/pal/200808050729_pal_skandinavia_pinta.grib");
const std::string PRODUCER = "pal_skandinavia";
const double LON = 24.94;
const double LAT = 60.17;

using GridEngine = SmartMet::Engine::Grid::Engine;

class TestEngine : public GridEngine
{
 public:
  explicit TestEngine(const char *configFile) : GridEngine(configFile) {}
  using GridEngine::writeMappingLine;
  using GridEngine::init;
  using GridEngine::applyBrowserConfiguration;
  using GridEngine::shutdown;
  using GridEngine::countGenerationGeometries;
};

void writeFile(const std::string &path, const std::string &contents)
{
  std::ofstream out(path);
  out << contents;
  BOOST_TEST_REQUIRE(out.good(), "cannot write " << path);
}

// The engine and its content directory, shared by all tests
struct World
{
  std::string dir;
  std::unique_ptr<TestEngine> engine;
  GRID::GridFile file;

  // With autoMappings the only mapping file is the one the engine generates from the content.
  // With geometryRecords the content server has the geometry information of the generation (like
  // radon2smartmet sets it), otherwise not (like filesys2smartmet).
  explicit World(bool autoMappings = false,
                 const std::string &dataServerSettings = "",
                 const std::string &contentCacheSettings = "",
                 const std::string &engineSettings = "",
                 bool geometryRecords = false)
  {
    if (!exists(CONFIG) || !exists(PAL))
      return;  // the tests fail (or are skipped) on the missing fixtures

    char tmpl[] = "/tmp/gridenginetest-XXXXXX";
    dir = mkdtemp(tmpl);

    Identification::gridDef.init(CONFIG);
    file.read(PAL);

    // ---- Content CSV files ----

    T::ProducerInfo producer;
    producer.mProducerId = 1;
    producer.mName = PRODUCER;
    producer.mTitle = PRODUCER;
    producer.mSourceId = 100;

    T::GenerationInfo generation;
    generation.mGenerationId = 1;
    generation.mProducerId = 1;
    generation.mName = PRODUCER + ":20080805T050000";
    generation.mAnalysisTime = "20080805T050000";
    generation.mStatus = T::GenerationInfo::Status::Ready;
    generation.mSourceId = 100;

    T::FileInfo fileInfo;
    fileInfo.mFileId = 1;
    fileInfo.mProducerId = 1;
    fileInfo.mGenerationId = 1;
    fileInfo.mName = PAL;
    fileInfo.mFileType = file.getFileType();
    fileInfo.mServerType = T::FileInfo::ServerType::Filesys;
    fileInfo.mSourceId = 100;

    std::string content;
    std::set<std::string> mappings;
    std::set<T::GeometryId> geometryIds;
    for (uint i = 0; i < file.getNumberOfMessages(); i++)
    {
      GRID::Message *m = file.getMessageByIndex(i);
      T::ContentInfo c = contentInfo(i);
      geometryIds.insert(c.mGeometryId);
      content += c.getCsv() + "\n";
      mappings.insert(PRODUCER + ";" + m->getFmiParameterName() + ";2;" + m->getFmiParameterName() + ";" +
                      std::to_string(c.mGeometryId) + ";1;" + std::to_string(c.mFmiParameterLevelId) +
                      ";" + std::to_string(c.mParameterLevel) + ";1;1;1;0;E;;;1;");
    }

    writeFile(dir + "/producers.csv", producer.getCsv() + "\n");
    writeFile(dir + "/generations.csv", generation.getCsv() + "\n");
    std::string geometries;
    if (geometryRecords)
    {
      for (T::GeometryId geometryId : geometryIds)
      {
        T::GeometryInfo geometry;
        geometry.mProducerId = 1;
        geometry.mGenerationId = 1;
        geometry.mGeometryId = geometryId;
        geometry.mSourceId = 100;
        geometry.mModificationTime = time(nullptr);
        geometry.mStatus = T::GeometryInfo::Status::Ready;
        geometries += geometry.getCsv() + "\n";
      }
    }
    writeFile(dir + "/geometries.csv", geometries);
    writeFile(dir + "/files.csv", fileInfo.getCsv() + "\n");
    writeFile(dir + "/content.csv", content);

    std::string mappingText;
    for (const auto &m : mappings)
      mappingText += m + "\n";
    writeFile(dir + "/mapping_generated.csv", mappingText);

    // ---- Engine configuration from the test configuration ----

    std::ifstream in(std::string(GRID_TEST_DIR) + "/engine/grid-engine.conf");
    std::stringstream buf;
    buf << in.rdbuf();
    std::string conf = buf.str();
    boost::replace_all(conf, "%(DIR)", std::string(GRID_TEST_DIR) + "/engine");
    boost::replace_all(conf, "type = \"redis\"", "type = \"file\"");
    boost::replace_all(conf, "contentDir          = \"$(HOME)/Data\"", "contentDir = \"" + dir + "\"");
    boost::replace_all(conf, "directory = \"/usr/share/smartmet/test/data\"", "directory = \"\"");
    boost::replace_all(conf,
                       "\"" + std::string(GRID_TEST_DIR) + "/engine/mapping_fmi_test.csv\",",
                       "\"" + dir + "/mapping_generated.csv\",\n    \"" + std::string(GRID_TEST_DIR) +
                           "/engine/mapping_fmi_test.csv\",");
    // Producer aliases referring to themselves, for the test of such aliases
    writeFile(dir + "/producerAlias_loops.cfg", "selfalias:SelfAlias\nloopa:loopb\nloopb:loopa\n");
    boost::replace_all(conf,
                       "\"" + std::string(GRID_TEST_DIR) + "/engine/producerAlias_test.cfg\"",
                       "\"" + std::string(GRID_TEST_DIR) + "/engine/producerAlias_test.cfg\",\n    \"" + dir +
                           "/producerAlias_loops.cfg\"");
    // A comment for the test of the admin page which shows the file
    conf += "\n# Markup <b>characters</b> & such are shown as text\n";
    // No content cache: the file content source has no events. The cache settings are tested
    // with the cache, over a file content source with events.
    if (contentCacheSettings.empty())
      boost::replace_all(conf, "enabled = true\n    requestForwardEnabled", "enabled = false\n    requestForwardEnabled");
    else
      boost::replace_all(conf, "eventListMaxSize = 0", "eventListMaxSize = 100000");
    if (autoMappings)
    {
      const std::string autoFile = dir + "/mapping_fmi_auto.csv";
      boost::replace_all(conf, "fmi     = \"\"", "fmi     = \"" + autoFile + "\"");
      const std::string testDir = std::string(GRID_TEST_DIR) + "/engine/";
      boost::replace_all(conf, "\"" + dir + "/mapping_generated.csv\",", "");
      for (const std::string name : {"mapping_fmi_test.csv", "mapping_fmi_auto.csv", "mapping_newbase_test.csv"})
        boost::replace_all(conf, "\"" + testDir + name + "\",", "");
      boost::replace_all(conf, "\"" + testDir + "mapping_newbase_auto.csv\"", "\"" + autoFile + "\"");
    }
    if (!dataServerSettings.empty())
      boost::replace_all(conf, "data-server :\n{\n", "data-server :\n{\n" + dataServerSettings + "\n");
    if (!contentCacheSettings.empty())
      boost::replace_all(conf,
                         "    requestForwardEnabled = false\n",
                         contentCacheSettings + "\n    requestForwardEnabled = false\n");
    if (!engineSettings.empty())
      boost::replace_first(conf, "grid :\n{\n", "grid :\n{\n" + engineSettings + "\n");
    writeFile(dir + "/grid-engine.conf", conf);

    engine = std::make_unique<TestEngine>((dir + "/grid-engine.conf").c_str());
    engine->init();
  }

  ~World()
  {
    if (engine)
      engine->shutdown();
    engine.reset();
    if (!dir.empty())
      std::filesystem::remove_all(dir);
  }

  // The content record of a message of the file
  T::ContentInfo contentInfo(uint i)
  {
    GRID::Message *m = file.getMessageByIndex(i);
    T::ContentInfo c;
    c.mFileId = 1;
    c.mMessageIndex = i;
    c.mProducerId = 1;
    c.mGenerationId = 1;
    c.mFileType = m->getMessageType();
    c.mFilePosition = m->getFilePosition();
    c.mMessageSize = m->getMessageSize();
    c.setForecastTime(m->getForecastTime());
    c.mFmiParameterId = m->getFmiParameterId();
    c.setFmiParameterName(m->getFmiParameterName());
    c.mFmiParameterLevelId = m->getFmiParameterLevelId();
    c.mParameterLevel = m->getGridParameterLevel();
    c.mForecastType = m->getForecastType();
    c.mForecastNumber = m->getForecastNumber();
    c.mGeometryId = m->getGridGeometryId();
    c.mSourceId = 100;
    return c;
  }

  double direct(const std::string &param, const std::string &time, double lat, double lon)
  {
    for (uint i = 0; i < file.getNumberOfMessages(); i++)
    {
      GRID::Message *m = file.getMessageByIndex(i);
      if (m->getFmiParameterName() == param && m->getForecastTime() == time)
        return m->getGridValueByLatLonCoordinate(lat, lon, T::AreaInterpolationMethod::Linear);
    }
    return ParamValueMissing;
  }
};

World *world = nullptr;

struct GlobalFixture
{
  GlobalFixture() {}
  ~GlobalFixture()
  {
    delete world;
    world = nullptr;
  }
};

World &theWorld()
{
  if (world == nullptr)
    world = new World();
  BOOST_TEST_REQUIRE(world->engine.get() != nullptr, "the engine was not initialized");
  return *world;
}

bool close(double a, double b) { return std::fabs(a - b) <= 1e-3 * std::max(1.0, std::fabs(b)); }

}  // namespace

BOOST_TEST_GLOBAL_FIXTURE(GlobalFixture);

BOOST_AUTO_TEST_SUITE(engine, *fixtures({CONFIG, PAL}))

BOOST_AUTO_TEST_CASE(producers)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        string_vec producers;
        w.engine->getProducerList(producers);
        // The engine reports the producer names in upper case
        BOOST_TEST((std::find(producers.begin(), producers.end(), "PAL_SKANDINAVIA") != producers.end()));

        T::ProducerInfo info;
        BOOST_TEST(w.engine->getProducerInfoByName(PRODUCER, info));
        BOOST_TEST(info.mProducerId == 1U);
        BOOST_TEST(!w.engine->getProducerInfoByName("no_such_producer", info));
      });
}

BOOST_AUTO_TEST_CASE(parameter_mappings)
{
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        QueryServer::ParameterMapping_vec mappings;
        w.engine->getParameterMappings(PRODUCER, "Temperature", false, mappings);
        BOOST_TEST_REQUIRE(!mappings.empty());
        BOOST_TEST(mappings[0].mProducerName == PRODUCER);
        BOOST_TEST(mappings[0].mGeometryId == 5900);

        // The names the mappings give to FMI parameters, as a query may use them
        std::map<std::string, std::set<std::string>> names;
        w.engine->getParameterMappingNames(PRODUCER, {"RH-PRCNT", "NO-SUCH-PARAMETER"}, names);
        BOOST_TEST_REQUIRE(names.count("RH-PRCNT") == 1U);
        BOOST_TEST(names["RH-PRCNT"].count("Humidity") == 1U);
        BOOST_TEST(names.count("NO-SUCH-PARAMETER") == 0U);
        // A mapping to the name itself adds nothing
        std::map<std::string, std::set<std::string>> same;
        w.engine->getParameterMappingNames(PRODUCER, {mappings[0].mParameterKey}, same);
        BOOST_TEST(same[mappings[0].mParameterKey].count(mappings[0].mParameterKey) == 0U);
        std::map<std::string, std::set<std::string>> other;
        w.engine->getParameterMappingNames("no_such_producer", {"RH-PRCNT"}, other);
        BOOST_TEST(other.empty());

        QueryServer::ParameterMapping_vec none;
        w.engine->getParameterMappings(PRODUCER, "NoSuchParameter", false, none);
        BOOST_TEST(none.empty());

        std::set<T::ParamLevelId> levelIds;
        w.engine->getProducerParameterLevelIdList(PRODUCER, levelIds);
        BOOST_TEST(levelIds.count(1) == 1U);
      });
}

BOOST_AUTO_TEST_CASE(point_time_series)
{
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        T::AttributeList attributes;
        attributes.addAttribute("starttime", "20080805T050000");
        attributes.addAttribute("endtime", "20080806T040000");
        attributes.addAttribute("timestep", "data");
        attributes.addAttribute("producer", PRODUCER);
        attributes.addAttribute("param", "Temperature,WindSpeedMS");
        attributes.addAttribute("areaInterpolationMethod", "1");

        QueryServer::Query query;
        QueryServer::QueryConfigurator configurator;
        configurator.configure(query, attributes);
        query.mCoordinateType = T::CoordinateTypeValue::LATLON_COORDINATES;
        T::Coordinate_vec point;
        point.emplace_back(LON, LAT);
        query.mAreaCoordinates.push_back(point);

        BOOST_TEST_REQUIRE(w.engine->executeQuery(query) == 0);
        BOOST_TEST_REQUIRE(query.mQueryParameterList.size() == 2U);
        for (const auto &param : query.mQueryParameterList)
        {
          BOOST_TEST_CONTEXT(param.mParam)
          {
            BOOST_TEST_REQUIRE(param.mValueList.size() == 24U);
            for (const auto &pv : param.mValueList)
            {
              T::GridValue gv;
              BOOST_TEST_REQUIRE(pv->mValueList.getLength() == 1U);
              pv->mValueList.getGridValueByIndex(0, gv);
              const std::string time = utcTimeFromTimeT(pv->mForecastTimeUTC);
              const double expected = w.direct(param.mParam, time, LAT, LON);
              BOOST_TEST(close(gv.mValue, expected), time << ": engine " << gv.mValue << ", grib " << expected);
            }
          }
        }
      });
}

BOOST_AUTO_TEST_CASE(content_tables)
{
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        auto producers = w.engine->getProducerInfo(std::optional<std::string>(PRODUCER), "iso");
        BOOST_TEST(producers.get() != nullptr);
        auto generations = w.engine->getGenerationInfo(std::optional<std::string>(PRODUCER), "iso");
        BOOST_TEST(generations.get() != nullptr);
      });
}

// An empty item in a line of the producer status file is not a producer
BOOST_AUTO_TEST_CASE(empty_producer_status_item)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        auto contentServer = w.engine->getContentServer_sptr();
        BOOST_TEST_REQUIRE(contentServer.get() != nullptr);

        T::GeometryInfoList geometries;
        std::map<std::string, std::vector<std::pair<uint, int>>> counters;
        BOOST_TEST(!w.engine->countGenerationGeometries("", time(nullptr), *contentServer, geometries, counters));
        BOOST_TEST(counters.empty());
      });
}

// A producer alias which refers to itself, directly or through other aliases, is used as the
// name of the producer. Following such aliases used to overflow the stack.
BOOST_AUTO_TEST_CASE(cyclic_producer_alias)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        using SmartMet::Engine::Grid::ParameterDetails_vec;

        ParameterDetails_vec self;
        w.engine->getParameterDetails("selfalias", "Temperature", self);
        BOOST_TEST_REQUIRE(self.size() == 1U);
        BOOST_TEST(self[0].mProducerName == "selfalias;Temperature");

        ParameterDetails_vec loop;
        w.engine->getParameterDetails("loopa", "Temperature", loop);
        BOOST_TEST_REQUIRE(loop.size() == 1U);
        BOOST_TEST(loop[0].mProducerName == "loopb;Temperature");

        // An alias of a producer is followed as before
        ParameterDetails_vec pal;
        w.engine->getParameterDetails("pal", "Temperature", pal);
        BOOST_TEST_REQUIRE(pal.size() == 1U);
        BOOST_TEST(pal[0].mProducerName == PRODUCER + ";Temperature");
        BOOST_TEST(pal[0].mOriginalProducer == PRODUCER);
      });
}

// The admin pages which show a file show its text: characters which are HTML markup are escaped
BOOST_AUTO_TEST_CASE(browser_file_page_escapes_markup)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        SessionManagement::SessionInfo session;
        session.setAttribute("grid-admin", "page", "configurationFile");
        Spine::HTTP::Request request;
        Spine::HTTP::Response response;
        BOOST_TEST_REQUIRE(w.engine->browserRequest(session, request, response));

        const std::string content = response.getContent();
        BOOST_TEST(content.find("# Markup &lt;b&gt;characters&lt;/b&gt; &amp; such are shown as text") !=
                   std::string::npos);
        BOOST_TEST(content.find("<b>characters</b>") == std::string::npos);
      });
}

// The browser is enabled unless the configuration says otherwise, also when the settings are
// read again from a modified configuration file
BOOST_AUTO_TEST_CASE(browser_default_survives_configuration_reload)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        ConfigurationFile configurationFile;
        configurationFile.readFile(w.dir + "/grid-engine.conf");
        bool enabled = false;
        BOOST_TEST_REQUIRE(
            !configurationFile.getAttributeValue("smartmet.engine.grid.browser.enabled", enabled),
            "the test configuration is expected to have no browser.enabled setting");

        BOOST_TEST(w.engine->isBrowserEnabled());
        w.engine->applyBrowserConfiguration(configurationFile);
        BOOST_TEST(w.engine->isBrowserEnabled());
      });
}

// A parameter with no producer mapping is requested by its name as such, also when the
// producer or the parameter name is an alias ("pal:pal_skandinavia" and "fog:FogIntensity" in
// the test configuration). The name used to get a producer field naming no producer, and the
// query returned no values.
BOOST_AUTO_TEST_CASE(parameter_string_of_aliases_without_mapping)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();
        BOOST_TEST(w.engine->getParameterString(PRODUCER, "Temperature") == "Temperature");
        BOOST_TEST(w.engine->getParameterString("pal", "Temperature") == "Temperature");
        BOOST_TEST(w.engine->getParameterString(PRODUCER, "fog") == "fog");
        BOOST_TEST(w.engine->getParameterString("pal", "fog") == "fog");

        T::AttributeList attributes;
        attributes.addAttribute("starttime", "20080805T050000");
        attributes.addAttribute("endtime", "20080805T080000");
        attributes.addAttribute("timestep", "data");
        attributes.addAttribute("producer", "pal");
        attributes.addAttribute("param", w.engine->getParameterString("pal", "Temperature"));

        QueryServer::Query query;
        QueryServer::QueryConfigurator configurator;
        configurator.configure(query, attributes);
        query.mCoordinateType = T::CoordinateTypeValue::LATLON_COORDINATES;
        T::Coordinate_vec point;
        point.emplace_back(LON, LAT);
        query.mAreaCoordinates.push_back(point);

        BOOST_TEST_REQUIRE(w.engine->executeQuery(query) == 0);
        BOOST_TEST_REQUIRE(query.mQueryParameterList.size() == 1U);
        BOOST_TEST(query.mQueryParameterList[0].mValueList.size() == 4U);
      });
}

// An automatically generated mapping line has the same fields for all source parameter key
// types: 8 identification fields, 3 interpolation methods, group flags, search flag, the two
// conversion functions and the default precision. A newbase source got two extra empty fields
// before the precision.
BOOST_AUTO_TEST_CASE(generated_mapping_line_fields)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto &w = theWorld();

        auto line = [&w](T::ParamKeyType sourceKeyType)
        {
          const std::string path = w.dir + "/mapping_line.csv";
          std::vector<std::string> pl{PRODUCER, "T-K", "2", "T-K", "5900", "1", "6"};
          {
            std::ofstream out(path);
            w.engine->writeMappingLine(out, pl, "2", 'E', sourceKeyType, T::ParamKeyTypeValue::FMI_NAME);
          }
          std::ifstream in(path);
          std::string text;
          std::getline(in, text);
          return text;
        };

        const auto fmi = line(T::ParamKeyTypeValue::FMI_NAME);
        const auto newbase = line(T::ParamKeyTypeValue::NEWBASE_ID);
        const auto netcdf = line(T::ParamKeyTypeValue::NETCDF_NAME);

        BOOST_TEST(std::count(fmi.begin(), fmi.end(), ';') == 16, "FMI source: " << fmi);
        BOOST_TEST(std::count(newbase.begin(), newbase.end(), ';') == 16, "newbase source: " << newbase);
        BOOST_TEST(std::count(netcdf.begin(), netcdf.end(), ';') == 16, "NetCDF source: " << netcdf);
      });
}

BOOST_AUTO_TEST_SUITE_END()

// The mappings the engine generates from the content are in use as soon as they have been
// written, not only after the next update of the mappings five minutes later
BOOST_AUTO_TEST_CASE(generated_mappings_are_in_use_after_init, *fixtures({CONFIG, PAL}))
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        World w(true);
        BOOST_TEST_REQUIRE(w.engine.get() != nullptr);

        std::ifstream in(w.dir + "/mapping_fmi_auto.csv");
        std::stringstream generated;
        generated << in.rdbuf();
        BOOST_TEST_REQUIRE(generated.str().find(PRODUCER + ";TEMPERATURE;") != std::string::npos,
                           "the engine did not generate a mapping for the temperature");

        QueryServer::ParameterMapping_vec mappings;
        w.engine->getParameterMappings(PRODUCER, "Temperature", false, mappings);
        BOOST_TEST(!mappings.empty());
      });
}

// The maximum number of values of a rectangle request of the data server is configurable
BOOST_AUTO_TEST_CASE(data_server_max_rectangle_values)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        World w(false, "  maxRectangleValues = 100");
        BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
        auto dataServer = w.engine->getDataServer_sptr();

        double_vec modificationParameters;
        T::ParamValue_vec values;
        BOOST_TEST(dataServer->getGridValueVectorByRectangle(
                       0, 1, 0, T::CoordinateTypeValue::GRID_COORDINATES, 10, 10, 0, 0, 1, 1, 0, 0,
                       modificationParameters, values) == 0);
        BOOST_TEST(values.size() == 100U);

        values.clear();
        BOOST_TEST(dataServer->getGridValueVectorByRectangle(
                       0, 1, 0, T::CoordinateTypeValue::GRID_COORDINATES, 11, 10, 0, 0, 1, 1, 0, 0,
                       modificationParameters, values) == DataServer::Result::TOO_MANY_VALUES);
        BOOST_TEST(values.empty());
      });
}

// The wait for missing event ids is configured for the content cache and the data server, which
// both apply the events of their content server in id order. The data server uses the cache's
// setting unless it has its own.
BOOST_AUTO_TEST_CASE(event_gap_wait_time_reaches_the_cache_and_the_data_server)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        auto waitTimes = [](World &w)
        {
          auto contentServer = w.engine->getContentServer_sptr();
          auto dataServer = w.engine->getDataServer_sptr();
          auto *cache = dynamic_cast<ContentServer::CacheImplementation *>(contentServer.get());
          auto *local = dynamic_cast<DataServer::ServiceImplementation *>(dataServer.get());
          BOOST_TEST_REQUIRE(cache != nullptr, "the content cache is expected to be enabled");
          BOOST_TEST_REQUIRE(local != nullptr, "the data server is expected to be local");
          return std::make_pair(cache->getEventGapWaitTime(), local->getEventGapWaitTime());
        };

        {
          World w(false, "", "    eventGapWaitTime = 7");
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto times = waitTimes(w);
          BOOST_TEST(times.first == 7U);
          BOOST_TEST(times.second == 7U);
        }
        {
          World w(false, "  eventGapWaitTime = 3", "    eventGapWaitTime = 7");
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto times = waitTimes(w);
          BOOST_TEST(times.first == 7U);
          BOOST_TEST(times.second == 3U);
        }
      });
}

// The engine metadata of the producer as text, and its forecast times
std::pair<std::string, std::set<std::string>> engineMetadata(World &w)
{
  std::ostringstream text;
  std::set<std::string> times;
  for (const auto &md : w.engine->getEngineMetadata(PRODUCER.c_str()))
  {
    text << md.producerName << ' ' << md.generationId << ' ' << md.geometryId << ' ' << md.levelId << " times";
    for (const auto &t : md.times)
      text << ' ' << t;
    text << " levels";
    for (auto level : md.levels)
      text << ' ' << level;
    text << " parameters";
    for (const auto &p : md.parameters)
      text << ' ' << p.parameterName;
    text << '\n';
    times.insert(md.times.begin(), md.times.end());
  }
  return {text.str(), times};
}

// The content of a ready generation geometry is kept for the metadata requests while the
// modification times of the generation and the geometry stay the same (or until the check
// interval passes). Without geometry information in the content server (filesys2smartmet) or with
// metadataCheckInterval = 0 the content is read for each request.
BOOST_AUTO_TEST_CASE(engine_metadata_content_is_kept)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        const std::string newTime = "21000101T000000";

        // The metadata before and after a content with a new forecast time is added
        auto addContent = [&newTime](World &w)
        {
          auto before = engineMetadata(w);
          T::ContentInfo c = w.contentInfo(0);
          c.mMessageIndex = w.file.getNumberOfMessages();
          c.setForecastTime(newTime);
          BOOST_TEST_REQUIRE(w.engine->getContentServer_sptr()->addContentInfo(0, c) == 0);
          auto after = engineMetadata(w);
          return std::make_pair(before, after);
        };

        std::string withoutRecords;
        {
          World w;
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto result = addContent(w);
          withoutRecords = result.first.first;
          BOOST_TEST(!result.first.second.empty());
          BOOST_TEST(result.first.second.count(newTime) == 0U);
          BOOST_TEST(result.second.second.count(newTime) == 1U);
        }
        {
          World w(false, "", "", "", true);
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto result = addContent(w);
          BOOST_TEST(result.first.first == withoutRecords);
          BOOST_TEST(result.second.first == result.first.first);
        }
        {
          World w(false, "", "", "  metadataCheckInterval = 0", true);
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto result = addContent(w);
          BOOST_TEST(result.first.first == withoutRecords);
          BOOST_TEST(result.second.second.count(newTime) == 1U);
        }
      });
}

// The rows of the gridgenerations table of the producer: geometry, time steps, first and last time,
// FMI parameters
std::string generationRows(World &w)
{
  auto table = w.engine->getGenerationInfo(std::optional<std::string>(PRODUCER), "iso");
  BOOST_TEST_REQUIRE(table.get() != nullptr);
  std::ostringstream text;
  for (auto row : table->rows())
  {
    for (std::size_t column : {1, 2, 4, 5, 7})
      text << table->get(column, row, "") << ' ';
    text << '\n';
  }
  return text.str();
}

// The gridgenerations table uses the contents kept for the engine metadata
BOOST_AUTO_TEST_CASE(generation_info_content_is_kept)
{
  requireFixture(CONFIG);
  requireFixture(PAL);
  withFmiErrors(
      []
      {
        // The rows before and after a content with a new forecast time is added
        auto addContent = [](World &w)
        {
          auto before = generationRows(w);
          T::ContentInfo c = w.contentInfo(0);
          c.mMessageIndex = w.file.getNumberOfMessages();
          c.setForecastTime("21000101T000000");
          BOOST_TEST_REQUIRE(w.engine->getContentServer_sptr()->addContentInfo(0, c) == 0);
          auto after = generationRows(w);
          return std::make_pair(before, after);
        };

        std::string withoutRecords;
        {
          World w;
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto result = addContent(w);
          withoutRecords = result.first;
          BOOST_TEST(!result.first.empty());
          BOOST_TEST(result.second.find("21000101T000000") != std::string::npos);
        }
        {
          World w(false, "", "", "", true);
          BOOST_TEST_REQUIRE(w.engine.get() != nullptr);
          auto result = addContent(w);
          BOOST_TEST(result.first == withoutRecords);
          BOOST_TEST(result.second == result.first);
        }
      });
}

// The minimal configuration documented in the README for disabling the engine
BOOST_AUTO_TEST_CASE(geometry_content_changes_are_described)
{
  using Content = SmartMet::Engine::Grid::GeometryContent;
  Content oldContent;
  oldContent.allLevelsRead = true;
  oldContent.times = {"20261208T000000", "20261208T010000"};
  oldContent.paramKeys = {"T-K"};
  oldContent.levels[1].times = oldContent.times;
  oldContent.levels[1].levels = {0};
  oldContent.levels[2].times = {"20261208T000000"};

  Content newContent = oldContent;
  BOOST_TEST(newContent.describeChanges(oldContent).empty());

  newContent.times = {"20261208T010000", "20261208T020000", "20261208T030000", "20261208T040000",
                      "20261208T050000"};
  newContent.paramKeys = {"T-K", "RH-PRCNT"};
  newContent.levels[1].levels = {0, 2};
  // A level type read only in one of the contents is not compared
  newContent.levels.erase(2);
  newContent.levels[3].times = {"20261208T000000"};

  BOOST_TEST(newContent.describeChanges(oldContent) ==
             " times added 4 (20261208T020000, 20261208T030000, 20261208T040000, ...) removed 1 "
             "(20261208T000000); parameters added 1 (RH-PRCNT); level type 1 levels added 1 (2)");

  // Without the summary of all levels in both only the level types are compared
  oldContent.allLevelsRead = false;
  BOOST_TEST(newContent.describeChanges(oldContent) == " level type 1 levels added 1 (2)");
}

BOOST_AUTO_TEST_CASE(disabled_engine_minimal_config)
{
  withFmiErrors(
      []
      {
        char tmpl[] = "/tmp/grid-engine-disabled-XXXXXX";
        const std::string dir = mkdtemp(tmpl);
        const std::string path = dir + "/grid-engine.conf";
        writeFile(path,
                  "smartmet :\n{\n  engine :\n  {\n    grid :\n    {\n      enabled = false\n"
                  "    }\n  }\n}\n");
        {
          TestEngine engine(path.c_str());
          engine.init();
          BOOST_TEST(!engine.isEnabled());
          engine.shutdown();
        }
        std::filesystem::remove_all(dir);
      });
}
