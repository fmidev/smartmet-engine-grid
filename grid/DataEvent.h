#pragma once

#include <grid-content/contentServer/definition/ServiceInterface.h>
#include <grid-files/common/Typedefs.h>
#include <macgyver/AtomicSharedPtr.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>


namespace SmartMet
{
namespace Engine
{
namespace Grid
{

// ====================================================================================
/*!
 *  \brief Notification on a generation added to, updated in or removed from the
 *         content information.
 *
 *  Plugins may register a listener with Engine::addDataListener() to be told when
 *  data changes, for example to precalculate products for new data. Content arrives
 *  file by file, hence a generation is usually reported as Added once and then as
 *  Updated a number of times while the rest of its files are registered. Listeners
 *  wishing to process complete generations should wait until the updates stop.
 */
// ====================================================================================

struct DataEvent
{
  enum class Type
  {
    Added,      // a new generation
    Updated,    // the generation or its content changed
    Removed     // the generation was deleted
  };

  Type              type = Type::Added;
  std::string       producer;             // producer name
  T::ProducerId     producerId = 0;
  T::GenerationId   generationId = 0;
  std::string       analysisTime;         // as in T::GenerationInfo, e.g. 20261218T060000
  uchar             status = 0;           // T::GenerationInfo::Status
};

using DataEvents = std::vector<DataEvent>;
using DataListener = std::function<void(const DataEvent& event)>;



// ====================================================================================
/*!
 *  \brief Turns the event list of a content server into DataEvents
 *
 *  poll() is called periodically from a single thread. It reads the new events of
 *  the content server, resolves the generations they concern and calls the
 *  listeners outside of any lock. A gap in the event ids, a reload of the content
 *  server or an event deleting a list of records makes the tracker compare the
 *  generation list of the content server with the generations it knows instead.
 *
 *  Listeners are kept in an immutable map which is replaced whenever a listener is
 *  added or removed, hence notifying takes no lock that requests would take.
 *
 *  A listener is not running anymore when removeListener() or clear() returns, hence they
 *  must not be called while holding a lock the listener takes.
 */
// ====================================================================================

class DataEventTracker
{
  public:

    std::size_t         addListener(DataListener listener,bool replay);
    void                removeListener(std::size_t token);
    void                clear();

    void                poll(ContentServer::ServiceInterface& contentServer);

  private:

    struct Generation
    {
      T::ProducerId     producerId = 0;
      std::string       producer;
      std::string       analysisTime;
      uchar             status = 0;
      time_t            modificationTime = 0;
    };

    using Generations = std::map<T::GenerationId,Generation>;
    using Listeners = std::map<std::size_t,DataListener>;

    bool                initialize(ContentServer::ServiceInterface& contentServer);
    void                resync(ContentServer::ServiceInterface& contentServer,DataEvents& events);
    bool                readGenerations(ContentServer::ServiceInterface& contentServer,Generations& generations);
    std::string         producerName(ContentServer::ServiceInterface& contentServer,T::ProducerId producerId);
    bool                eventsRestarted(ContentServer::ServiceInterface& contentServer);
    void                notify(const DataEvents& events) const;

    static DataEvent    makeEvent(DataEvent::Type type,T::GenerationId generationId,const Generation& generation);

    // Listener registry
    std::mutex                              mListenerMutex;
    Fmi::AtomicSharedPtr<const Listeners>   mListeners{std::make_shared<const Listeners>()};
    std::size_t                             mNextToken = 1;

    // Held while a listener is called, so that a listener is not running anymore once it has been
    // removed. Recursive since a listener may remove itself.
    mutable std::recursive_mutex            mCallMutex;

    // Tracking state, modified only by poll() while holding mStateMutex
    mutable std::mutex                      mStateMutex;
    bool                                    mInitialized = false;
    bool                                    mResyncPending = false;
    std::set<T::GenerationId>               mPendingGenerations;  // lookup failed, tried again
    std::set<T::FileId>                     mPendingFiles;        // lookup failed, tried again
    T::EventId                              mNextEventId = 0;
    time_t                                  mServerTime = 0;
    Generations                             mGenerations;
    std::map<T::ProducerId,std::string>     mProducerNames;
};

}  // namespace Grid
}  // namespace Engine
}  // namespace SmartMet
