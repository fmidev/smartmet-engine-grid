#include "Preloader.h"
#include "Engine.h"
#include <grid-files/identification/GridDef.h>
#include <spine/Reactor.h>
#include <chrono>
#include <condition_variable>
#include <optional>
#include <limits>
#include <algorithm>
#include <sys/resource.h>
#include <stdexcept>

namespace SmartMet::Engine::Grid
{
struct Preloader::Queue
{
  std::mutex mutex;
  std::condition_variable wake;
  bool stopping = false;
  std::optional<DataEvent> next;
  std::string latest;
  T::GenerationId current = 0;
  std::size_t revision = 0;

  // Only the worker touches these. A new pass on an idle server starts immediately.
  using Clock = std::chrono::steady_clock;
  std::chrono::milliseconds delay{0};
  std::optional<std::size_t> completed;
  std::optional<Clock::time_point> activity;

  // HandlerView accounts for the complete request, including rendering
  // after the Grid query returns. Never block a request on the worker.
  bool waitForIdle(std::size_t pass)
  {
    for (;;)
    {
      auto* reactor = Spine::Reactor::instance.load();
      const bool busy = reactor && reactor->activeRequestCount() != 0;
      const auto now = Clock::now();
      if (reactor && delay.count() > 0)
      {
        const auto count = reactor->completedRequestCount();
        if (busy || (completed && *completed != count))
          activity = now;
        completed = count;
      }
      std::unique_lock lock(mutex);
      if (stopping || revision != pass)
        return false;
      const auto elapsed =
          activity ? std::chrono::duration_cast<std::chrono::milliseconds>(now - *activity) : delay;
      if (!busy && (!reactor || elapsed >= delay))
        return true;
      // Request completion does not signal this queue. Only the worker
      // polls, and shutdown and replacement interrupt the wait.
      const auto poll = std::chrono::milliseconds(25);
      wake.wait_for(lock, busy ? poll : std::min(poll, delay - elapsed),
                    [&] { return stopping || revision != pass; });
    }
  }
};

Preloader::Preloader(Engine& grid, std::string producer, std::size_t limit, Select select,
                     Done done)
    : Preloader(grid, std::move(producer), limit, std::move(select), std::move(done),
                std::chrono::milliseconds::zero())
{
}

Preloader::Preloader(Engine& grid, std::string producer, std::size_t limit, Select select,
                     Done done, std::chrono::milliseconds resumeDelay)
    : engine(grid), queue(std::make_shared<Queue>())
{
  if (resumeDelay.count() < 0)
    throw std::invalid_argument("Preload resume delay cannot be negative");
  queue->delay = resumeDelay;
  auto server =
      std::dynamic_pointer_cast<DataServer::ServiceImplementation>(grid.getDataServer_sptr());
  if (!server || producer.empty() || !limit || !select)
    throw std::invalid_argument("Preloading requires local data, producer, budget and selection");

  // Reserve most of the configured capacity for normal requests. These
  // are per-pass limits, not a reservation in the shared eviction policy.
  const auto slots = grid.mNumOfCachedGrids / 4;
  limit = std::min(limit, std::size_t(grid.mMaxSizeOfCachedGridsInMegaBytes) * 250000);
  auto run = [q = queue, &grid, server, limit, slots, select, done]()
  {
#ifdef __linux__
    // On Linux this affects only the calling thread.
    (void)setpriority(PRIO_PROCESS, 0, 10);
#endif
    for (;;)
    {
      std::unique_lock lock(q->mutex);
      q->wake.wait(lock, [&] { return q->stopping || q->next.has_value(); });
      if (q->stopping)
        return;
      q->completed.reset();
      auto event = *q->next;
      q->next.reset();
      auto revision = q->revision;
      lock.unlock();
      Result result;
      try
      {
        auto content = grid.getContentServer_sptr();
        T::GenerationInfo gen;
        if (!content || content->getGenerationInfoById(0, event.generationId, gen) != 0 ||
            gen.mProducerId != event.producerId || gen.mAnalysisTime != event.analysisTime ||
            gen.mStatus != T::GenerationInfo::Status::Ready)
          result.superseded = true;

        // Request flag 0 orders records by file and message. Page through
        // metadata without materializing a whole model run.
        T::FileId file = 0;
        T::MessageIndex index = 0;
        constexpr uint page = 2048;
        while (!result.superseded && result.selected < slots && result.bytes < limit)
        {
          if (!q->waitForIdle(revision))
          {
            result.superseded = true;
            break;
          }
          T::ContentInfoList records;
          if (content->getContentListByGenerationId(0, event.generationId, file, index, page, 0,
                                                    records) != 0)
            throw std::runtime_error("Cannot list forecast messages");
          for (uint i = 0; i < records.getLength() && result.selected < slots; ++i)
          {
            {
              std::lock_guard guard(q->mutex);
              if (q->stopping || revision != q->revision)
              {
                result.superseded = true;
                break;
              }
            }
            const auto* msg = records.getContentInfoByIndex(i);
            if (!msg ||
                (msg->mFileType != T::FileTypeValue::Grib1 &&
                 msg->mFileType != T::FileTypeValue::Grib2 &&
                 msg->mFileType != T::FileTypeValue::Grib) ||
                !select(event, *msg))
              continue;
            uint nx = 0, ny = 0;
            if (!Identification::gridDef.getGridDimensionsByGeometryId(msg->mGeometryId, nx,
                                                                       ny) ||
                !nx || !ny || (limit - result.bytes) / sizeof(T::ParamValue) / nx < ny)
              continue;
            result.bytes += std::size_t(nx) * ny * sizeof(T::ParamValue);
            ++result.selected;
            uint key = 0;
            UInt64 stamp = 0;
            // Let an existing decode finish. After yielding, the
            // foreground request may have filled this cache entry.
            if (!q->waitForIdle(revision))
            {
              result.superseded = true;
              break;
            }
            if (server->getValueCacheKey(msg->mFileId, msg->mMessageIndex, key, stamp))
            {
              ++result.cached;
              continue;
            }
            double_vec params;
            T::ParamValue_vec values;
            if (server->getGridValueVector(0, msg->mFileId, msg->mMessageIndex, 0, params,
                                           values) == 0 &&
                values.size() == std::size_t(nx) * ny)
            {
              if (server->getValueCacheKey(msg->mFileId, msg->mMessageIndex, key, stamp))
                ++result.loaded;
              else
                ++result.uncached;
            }
            else
              result.failed = true;
          }
          if (records.getLength() < page || result.superseded)
            break;
          const auto* last = records.getContentInfoByIndex(page - 1);
          if (!last || last->mFileId < file ||
              (last->mFileId == file && last->mMessageIndex < index))
            throw std::runtime_error("Invalid grid content cursor");
          file = last->mFileId;
          index = last->mMessageIndex;
          if (index == std::numeric_limits<T::MessageIndex>::max())
          {
            if (file == std::numeric_limits<T::FileId>::max())
              break;
            ++file;
            index = 0;
          }
          else
            ++index;
        }
      }
      catch (...)
      {
        result.failed = true;
      }
      {
        std::lock_guard guard(q->mutex);
        if (q->stopping)
          return;
        result.superseded |= revision != q->revision;
      }
      if (done)
      {
        try
        {
          done(event, result);
        }
        catch (...)
        { /* A reporting callback must not kill the worker. */
        }
      }
    }
  };

  token = engine.addDataListener(
      [q = queue, producer](const DataEvent& event)
      {
        if (event.producer != producer || event.analysisTime.empty())
          return;
        std::lock_guard guard(q->mutex);
        if (event.analysisTime < q->latest)
          return;
        if (event.type == DataEvent::Type::Removed ||
            event.status != T::GenerationInfo::Status::Ready)
        {
          if (event.generationId == q->current)
          {
            ++q->revision;
            q->next.reset();
            q->latest.clear();
            q->current = 0;
            q->wake.notify_one();
          }
          return;
        }
        // A trickle of new files in the same generation schedules one more
        // pass without starving the later messages of the current pass.
        if (event.generationId != q->current || q->latest != event.analysisTime)
          ++q->revision;
        q->latest = event.analysisTime;
        q->current = event.generationId;
        q->next = event;
        q->wake.notify_one();
      });
  try
  {
    worker = std::thread(std::move(run));
  }
  catch (...)
  {
    engine.removeDataListener(token);
    throw;
  }
}

Preloader::~Preloader()
{
  engine.removeDataListener(token);
  {
    std::lock_guard guard(queue->mutex);
    queue->stopping = true;
  }
  queue->wake.notify_one();
  worker.join();
}
}  // namespace SmartMet::Engine::Grid
