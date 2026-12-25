#include "DataEvent.h"
#include <grid-content/contentServer/definition/EventInfo.h>
#include <grid-content/contentServer/definition/EventInfoList.h>
#include <grid-content/contentServer/definition/FileInfo.h>
#include <grid-content/contentServer/definition/GenerationInfoList.h>
#include <grid-content/contentServer/definition/ProducerInfo.h>
#include <grid-content/contentServer/definition/ServiceResults.h>
#include <macgyver/Exception.h>
#include <algorithm>
#include <set>
#include <utility>


namespace SmartMet
{
namespace Engine
{
namespace Grid
{

namespace
{

// Session id used by the engine for its own content server requests
const T::SessionId sessionId = 0;

// Maximum number of events read per request
const int maxEventsPerRequest = 100000;


void callListener(const DataListener& listener,const DataEvent& event)
{
  // A failing listener must not disturb the engine or the other listeners
  try
  {
    listener(event);
  }
  catch (...)
  {
    Fmi::Exception exception(BCP,"Grid data listener failed",nullptr);
    exception.addParameter("Producer",event.producer);
    exception.addParameter("GenerationId",std::to_string(event.generationId));
    exception.printError();
  }
}


// Result of a content server lookup. A failure must not interrupt processing the events, since
// the event position has already moved past them.

template <typename F>
int lookup(const F& func)
{
  try
  {
    return func();
  }
  catch (...)
  {
    return ContentServer::Result::UNEXPECTED_EXCEPTION;
  }
}


// Events after which the generation list must be compared with the known one

bool requiresResync(uint type)
{
  switch (type)
  {
    case ContentServer::EventType::CLEAR:
    case ContentServer::EventType::CONTENT_SERVER_RELOAD:
    case ContentServer::EventType::STORAGE_CLEAR:
    case ContentServer::EventType::PRODUCER_DELETED:
    case ContentServer::EventType::PRODUCER_LIST_DELETED_BY_SOURCE_ID:
    case ContentServer::EventType::GENERATION_LIST_DELETED_BY_PRODUCER_ID:
    case ContentServer::EventType::GENERATION_LIST_DELETED_BY_SOURCE_ID:
      return true;
    default:
      return false;
  }
}

}  // namespace



/*! \brief Register a listener and return a token for removing it. If replay is true,
    the listener is first sent an Added event for every generation currently known.
    Events from the polling thread may arrive meanwhile, hence the listener may see
    the same generation more than once. */

std::size_t DataEventTracker::addListener(DataListener listener,bool replay)
{
  try
  {
    if (!listener)
      throw Fmi::Exception(BCP,"Cannot register an empty grid data listener");

    std::size_t token = 0;
    {
      std::scoped_lock lock(mListenerMutex);
      token = mNextToken++;
      auto listeners = std::make_shared<Listeners>(*mListeners.load());
      listeners->emplace(token,listener);
      mListeners.store(listeners);
    }

    if (replay)
    {
      DataEvents events;
      {
        std::scoped_lock lock(mStateMutex);
        for (const auto& gen : mGenerations)
          events.push_back(makeEvent(DataEvent::Type::Added,gen.first,gen.second));
      }
      for (const auto& event : events)
        callListener(listener,event);
    }

    return token;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Failed to add grid data listener");
  }
}



/*! \brief Remove a listener, waiting for it if it is running. Unknown tokens are ignored. */

void DataEventTracker::removeListener(std::size_t token)
{
  {
    std::scoped_lock lock(mListenerMutex);
    auto listeners = std::make_shared<Listeners>(*mListeners.load());
    listeners->erase(token);
    mListeners.store(listeners);
  }
  std::scoped_lock wait(mCallMutex);
}



/*! \brief Remove all listeners, waiting for the one running. */

void DataEventTracker::clear()
{
  {
    std::scoped_lock lock(mListenerMutex);
    mListeners.store(std::make_shared<const Listeners>());
  }
  std::scoped_lock wait(mCallMutex);
}



/*! \brief Process the new events of the content server and notify the listeners. */

void DataEventTracker::poll(ContentServer::ServiceInterface& contentServer)
{
  try
  {
    DataEvents events;
    {
      std::scoped_lock lock(mStateMutex);

      if (!mInitialized)
      {
        // Listeners registered before the first successful poll get the generations now
        if (initialize(contentServer))
        {
          for (const auto& gen : mGenerations)
            events.push_back(makeEvent(DataEvent::Type::Added,gen.first,gen.second));
        }
      }
      else
      {
        const bool listening = !mListeners.load()->empty();
        if (eventsRestarted(contentServer))
          mResyncPending = true;

        // Generations added or updated, in the order they were first seen
        std::vector<T::GenerationId> changed;
        std::set<T::GenerationId> changedSet;
        std::set<T::GenerationId> removed;
        std::map<T::FileId,T::GenerationId> fileGenerations;

        auto markChanged = [&](T::GenerationId generationId)
        {
          if (changedSet.insert(generationId).second)
            changed.push_back(generationId);
          removed.erase(generationId);
        };

        // Mark the generation of a file changed. A file whose lookup fails is tried again on the
        // next poll, unless it does not exist anymore.
        auto fileChanged = [&](T::FileId fileId)
        {
          auto pos = fileGenerations.find(fileId);
          if (pos == fileGenerations.end())
          {
            T::FileInfo fileInfo;
            T::GenerationId generationId = 0;
            const int result = lookup([&]() { return contentServer.getFileInfoById(sessionId,fileId,fileInfo); });
            if (result == ContentServer::Result::OK)
              generationId = fileInfo.mGenerationId;
            else if (result != ContentServer::Result::DATA_NOT_FOUND)
              mPendingFiles.insert(fileId);
            pos = fileGenerations.emplace(fileId,generationId).first;
          }
          if (pos->second != 0 && removed.find(pos->second) == removed.end())
            markChanged(pos->second);
        };

        for (auto generationId : std::exchange(mPendingGenerations,{}))
          markChanged(generationId);
        for (auto fileId : std::exchange(mPendingFiles,{}))
          fileChanged(fileId);

        while (true)
        {
          T::EventInfoList eventList;
          if (contentServer.getEventInfoList(sessionId,0,mNextEventId,maxEventsPerRequest,eventList) != ContentServer::Result::OK)
            break;

          T::EventInfo *event = eventList.getFirstEvent();
          if (event == nullptr)
            break;

          // Events were lost if the content server reloaded or the oldest events were dropped
          if (event->mServerTime != mServerTime || (mNextEventId > 0 && event->mEventId > mNextEventId))
            mResyncPending = true;
          mServerTime = event->mServerTime;

          for (; event != nullptr; event = event->nextItem)
          {
            mNextEventId = event->mEventId + 1;

            if (requiresResync(event->mType))
            {
              mResyncPending = true;
              continue;
            }

            switch (event->mType)
            {
              case ContentServer::EventType::GENERATION_ADDED:
              case ContentServer::EventType::GENERATION_UPDATED:
              case ContentServer::EventType::GENERATION_STATUS_CHANGED:
              case ContentServer::EventType::GEOMETRY_ADDED:
              case ContentServer::EventType::GEOMETRY_DELETED:
              case ContentServer::EventType::GEOMETRY_UPDATED:
              case ContentServer::EventType::GEOMETRY_STATUS_CHANGED:
              case ContentServer::EventType::GEOMETRY_LIST_DELETED_BY_GENERATION_ID:
                // mId1 is the generation id in all of these
                if (removed.find(event->mId1) == removed.end())
                  markChanged(event->mId1);
                break;

              case ContentServer::EventType::GENERATION_DELETED:
                removed.insert(event->mId1);
                if (changedSet.erase(event->mId1) > 0)
                  changed.erase(std::remove(changed.begin(),changed.end(),event->mId1),changed.end());
                break;

              case ContentServer::EventType::FILE_ADDED:
              case ContentServer::EventType::FILE_UPDATED:
              case ContentServer::EventType::CONTENT_ADDED:
              case ContentServer::EventType::CONTENT_UPDATED:
                // Content changes matter only to listeners, and resolving them costs a lookup
                if (listening)
                  fileChanged(event->mId1);
                break;

              default:
                break;
            }
          }

          if (eventList.getLength() < static_cast<uint>(maxEventsPerRequest))
            break;
        }

        if (mResyncPending)
        {
          resync(contentServer,events);
        }
        else
        {
          for (auto generationId : removed)
          {
            auto pos = mGenerations.find(generationId);
            if (pos != mGenerations.end())
            {
              events.push_back(makeEvent(DataEvent::Type::Removed,pos->first,pos->second));
              mGenerations.erase(pos);
            }
          }

          for (auto generationId : changed)
          {
            T::GenerationInfo info;
            const int result = lookup([&]() { return contentServer.getGenerationInfoById(sessionId,generationId,info); });
            if (result != ContentServer::Result::OK)
            {
              if (result != ContentServer::Result::DATA_NOT_FOUND)
                mPendingGenerations.insert(generationId);
              continue;
            }

            Generation gen;
            gen.producerId = info.mProducerId;
            gen.producer = producerName(contentServer,info.mProducerId);
            gen.analysisTime = info.mAnalysisTime;
            gen.status = info.mStatus;
            gen.modificationTime = info.mModificationTime;

            auto pos = mGenerations.find(generationId);
            const auto type = (pos == mGenerations.end() ? DataEvent::Type::Added : DataEvent::Type::Updated);
            mGenerations[generationId] = gen;
            events.push_back(makeEvent(type,generationId,gen));
          }
        }
      }
    }

    notify(events);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Grid data event polling failed");
  }
}



/*! \brief Check whether the event ids have started again from a smaller number, as they do when the
    content server is restarted. No events would be received after that. */

bool DataEventTracker::eventsRestarted(ContentServer::ServiceInterface& contentServer)
{
  try
  {
    T::EventInfo last;
    const int result = contentServer.getLastEventInfo(sessionId,0,last);

    // The id is zero while the content is being reloaded
    if (result != ContentServer::Result::OK || last.mEventId == 0 || last.mEventId + 1 >= mNextEventId)
      return false;

    mNextEventId = last.mEventId + 1;
    mServerTime = last.mServerTime;
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Operation failed!");
  }
}



/*! \brief Establish the event position and the generations. Returns false if the
    content server is not ready yet. */

bool DataEventTracker::initialize(ContentServer::ServiceInterface& contentServer)
{
  try
  {
    // The event position first: changes made before reading the generations may be
    // reported once more, but none are lost.

    T::EventInfo eventInfo;
    int result = contentServer.getLastEventInfo(sessionId,0,eventInfo);
    if (result == ContentServer::Result::OK)
      mNextEventId = eventInfo.mEventId + 1;
    else if (result == ContentServer::Result::DATA_NOT_FOUND)
      mNextEventId = 0;
    else
      return false;

    mServerTime = eventInfo.mServerTime;

    Generations generations;
    if (!readGenerations(contentServer,generations))
      return false;

    mGenerations = std::move(generations);
    mInitialized = true;
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Operation failed!");
  }
}



/*! \brief Compare the generation list of the content server with the known one. */

void DataEventTracker::resync(ContentServer::ServiceInterface& contentServer,DataEvents& events)
{
  try
  {
    Generations generations;
    if (!readGenerations(contentServer,generations))
      return;  // Try again on the next poll

    for (const auto& old : mGenerations)
    {
      if (generations.find(old.first) == generations.end())
        events.push_back(makeEvent(DataEvent::Type::Removed,old.first,old.second));
    }

    for (const auto& gen : generations)
    {
      auto pos = mGenerations.find(gen.first);
      if (pos == mGenerations.end())
        events.push_back(makeEvent(DataEvent::Type::Added,gen.first,gen.second));
      else if (pos->second.producerId != gen.second.producerId || pos->second.analysisTime != gen.second.analysisTime)
      {
        // The ids have started again, and the id now belongs to other data
        events.push_back(makeEvent(DataEvent::Type::Removed,pos->first,pos->second));
        events.push_back(makeEvent(DataEvent::Type::Added,gen.first,gen.second));
      }
      else if (pos->second.status != gen.second.status || pos->second.modificationTime != gen.second.modificationTime)
        events.push_back(makeEvent(DataEvent::Type::Updated,gen.first,gen.second));
    }

    mGenerations = std::move(generations);
    mResyncPending = false;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Operation failed!");
  }
}



/*! \brief Read all generations of the content server. */

bool DataEventTracker::readGenerations(ContentServer::ServiceInterface& contentServer,Generations& generations)
{
  try
  {
    T::GenerationInfoList list;
    if (contentServer.getGenerationInfoList(sessionId,list) != ContentServer::Result::OK)
      return false;

    const uint len = list.getLength();
    for (uint i = 0; i < len; i++)
    {
      const T::GenerationInfo *info = list.getGenerationInfoByIndex(i);
      if (info == nullptr)
        continue;

      Generation gen;
      gen.producerId = info->mProducerId;
      gen.producer = producerName(contentServer,info->mProducerId);
      gen.analysisTime = info->mAnalysisTime;
      gen.status = info->mStatus;
      gen.modificationTime = info->mModificationTime;
      generations[info->mGenerationId] = gen;
    }
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Operation failed!");
  }
}



/*! \brief Producer name for an id, cached. */

std::string DataEventTracker::producerName(ContentServer::ServiceInterface& contentServer,T::ProducerId producerId)
{
  try
  {
    auto pos = mProducerNames.find(producerId);
    if (pos != mProducerNames.end())
      return pos->second;

    T::ProducerInfo info;
    if (contentServer.getProducerInfoById(sessionId,producerId,info) != ContentServer::Result::OK)
      return {};  // not cached, the producer may appear later

    mProducerNames[producerId] = info.mName;
    return info.mName;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP,"Operation failed!");
  }
}



/*! \brief Send the events to the listeners. Must be called without holding mStateMutex. */

void DataEventTracker::notify(const DataEvents& events) const
{
  if (events.empty())
    return;

  const auto listeners = mListeners.load();
  for (const auto& event : events)
  {
    for (const auto& listener : *listeners)
    {
      std::scoped_lock lock(mCallMutex);
      const auto current = mListeners.load();
      if (current->find(listener.first) != current->end())
        callListener(listener.second,event);
    }
  }
}



DataEvent DataEventTracker::makeEvent(DataEvent::Type type,T::GenerationId generationId,const Generation& generation)
{
  DataEvent event;
  event.type = type;
  event.producer = generation.producer;
  event.producerId = generation.producerId;
  event.generationId = generationId;
  event.analysisTime = generation.analysisTime;
  event.status = generation.status;
  return event;
}

}  // namespace Grid
}  // namespace Engine
}  // namespace SmartMet
