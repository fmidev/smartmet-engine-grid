// Tests for turning content server events into data events.
//
// An in-memory content server with events enabled stands in for the content server cache of the
// engine, so no Redis or test data is needed.

#define BOOST_TEST_MODULE DataEventTest
#include <boost/test/included/unit_test.hpp>
#include <grid-content/contentServer/definition/FileInfo.h>
#include <grid-content/contentServer/definition/GenerationInfo.h>
#include <grid-content/contentServer/definition/ProducerInfo.h>
#include <grid-content/contentServer/memory/MemoryImplementation.h>
#include <stdexcept>
#include <string>
#include <vector>
#include "grid/DataEvent.h"

using namespace SmartMet;
using SmartMet::Engine::Grid::DataEvent;
using SmartMet::Engine::Grid::DataEventTracker;

namespace
{
const T::SessionId session = 0;

struct Content
{
  ContentServer::MemoryImplementation server;

  Content()
  {
    server.init(false, false, false, true, "", 0);

    T::ProducerInfo producer;
    producer.mProducerId = 10;
    producer.mName = "MEPS";
    producer.mSourceId = 1;
    BOOST_REQUIRE_EQUAL(server.addProducerInfo(session, producer), 0);
  }

  T::GenerationId addGeneration(T::GenerationId id, const std::string& analysisTime)
  {
    T::GenerationInfo gen;
    gen.mGenerationId = id;
    gen.mProducerId = 10;
    gen.mName = "MEPS:" + analysisTime;
    gen.mAnalysisTime = analysisTime;
    gen.mStatus = T::GenerationInfo::Status::Ready;
    gen.mSourceId = 1;
    BOOST_REQUIRE_EQUAL(server.addGenerationInfo(session, gen), 0);
    return gen.mGenerationId;
  }

  void addFile(T::FileId id, T::GenerationId generationId)
  {
    T::FileInfo file;
    file.mFileId = id;
    file.mProducerId = 10;
    file.mGenerationId = generationId;
    file.mFileType = 2;
    file.mName = "/tmp/meps_" + std::to_string(id) + ".grib";
    file.mSourceId = 1;
    BOOST_REQUIRE_EQUAL(server.addFileInfo(session, file), 0);
  }
};

struct Recorder
{
  std::vector<DataEvent> events;
  SmartMet::Engine::Grid::DataListener listener()
  {
    return [this](const DataEvent& e) { events.push_back(e); };
  }
};

}  // namespace

BOOST_AUTO_TEST_CASE(added_updated_removed)
{
  Content content;
  DataEventTracker tracker;
  Recorder rec;

  auto gen1 = content.addGeneration(1, "20261218T060000");

  // Listeners registered before the first poll get the generations on the first poll
  tracker.addListener(rec.listener(), true);
  BOOST_CHECK(rec.events.empty());
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 1U);
  BOOST_CHECK(rec.events[0].type == DataEvent::Type::Added);
  BOOST_CHECK_EQUAL(rec.events[0].producer, "MEPS");
  BOOST_CHECK_EQUAL(rec.events[0].producerId, 10U);
  BOOST_CHECK_EQUAL(rec.events[0].generationId, gen1);
  BOOST_CHECK_EQUAL(rec.events[0].analysisTime, "20261218T060000");

  // Nothing new
  rec.events.clear();
  tracker.poll(content.server);
  BOOST_CHECK(rec.events.empty());

  // A new generation and two files in it are one Added event
  auto gen2 = content.addGeneration(2, "20261218T090000");
  content.addFile(100, gen2);
  content.addFile(101, gen2);
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 1U);
  BOOST_CHECK(rec.events[0].type == DataEvent::Type::Added);
  BOOST_CHECK_EQUAL(rec.events[0].generationId, gen2);

  // More files in an existing generation are an Updated event
  rec.events.clear();
  content.addFile(102, gen2);
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 1U);
  BOOST_CHECK(rec.events[0].type == DataEvent::Type::Updated);
  BOOST_CHECK_EQUAL(rec.events[0].generationId, gen2);

  // A status change is an Updated event with the new status
  rec.events.clear();
  BOOST_REQUIRE_EQUAL(
      content.server.setGenerationInfoStatusById(session, gen2, T::GenerationInfo::Status::Running), 0);
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 1U);
  BOOST_CHECK(rec.events[0].type == DataEvent::Type::Updated);
  BOOST_CHECK_EQUAL(int(rec.events[0].status), int(T::GenerationInfo::Status::Running));

  // Deletion, also of content changed in the same poll, is just a Removed event
  rec.events.clear();
  content.addFile(103, gen1);
  BOOST_REQUIRE_EQUAL(content.server.deleteGenerationInfoById(session, gen1), 0);
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 1U);
  BOOST_CHECK(rec.events[0].type == DataEvent::Type::Removed);
  BOOST_CHECK_EQUAL(rec.events[0].generationId, gen1);
  BOOST_CHECK_EQUAL(rec.events[0].producer, "MEPS");
}

BOOST_AUTO_TEST_CASE(replay_and_listener_removal)
{
  Content content;
  DataEventTracker tracker;
  content.addGeneration(1, "20261218T060000");
  content.addGeneration(2, "20261218T090000");
  tracker.poll(content.server);

  Recorder replayed;
  auto token = tracker.addListener(replayed.listener(), true);
  BOOST_CHECK_EQUAL(replayed.events.size(), 2U);

  Recorder plain;
  tracker.addListener(plain.listener(), false);
  BOOST_CHECK(plain.events.empty());

  // A failing listener does not stop the others
  tracker.addListener([](const DataEvent&) { throw std::runtime_error("listener failure"); }, false);

  tracker.removeListener(token);
  tracker.removeListener(123456);  // unknown tokens are ignored

  content.addGeneration(3, "20261218T120000");
  tracker.poll(content.server);
  BOOST_CHECK_EQUAL(replayed.events.size(), 2U);
  BOOST_CHECK_EQUAL(plain.events.size(), 1U);

  tracker.clear();
  content.addGeneration(4, "20261218T150000");
  tracker.poll(content.server);
  BOOST_CHECK_EQUAL(plain.events.size(), 1U);
}

BOOST_AUTO_TEST_CASE(bulk_deletion_resyncs)
{
  Content content;
  DataEventTracker tracker;
  Recorder rec;
  content.addGeneration(1, "20261218T060000");
  content.addGeneration(2, "20261218T090000");
  tracker.poll(content.server);
  tracker.addListener(rec.listener(), false);

  // Deleting the generations of a producer is a single list event, the tracker must compare the
  // generation lists to tell what was removed
  BOOST_REQUIRE_EQUAL(content.server.deleteGenerationInfoListByProducerId(session, 10), 0);
  tracker.poll(content.server);
  BOOST_REQUIRE_EQUAL(rec.events.size(), 2U);
  for (const auto& e : rec.events)
    BOOST_CHECK(e.type == DataEvent::Type::Removed);
}
