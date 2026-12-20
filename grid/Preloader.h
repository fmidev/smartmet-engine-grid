#pragma once

#include "DataEvent.h"
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <thread>

namespace SmartMet::Engine::Grid
{
class Engine;

// Opt-in, one ordered stream of ready generations for one producer.
// byteLimit bounds the selected native float payload per pass, including hits.
// Both callbacks run on the worker. They must be thread-safe and outlive the
// subscription. Destroy it outside callbacks, before shutting down Engine
// or its Reactor. Never wait for completion inside an HTTP handler.
class Preloader
{
 public:
  struct Result
  {
    std::size_t selected = 0, cached = 0, loaded = 0, bytes = 0;
    std::size_t uncached = 0;
    bool failed = false, superseded = false;
  };
  using Select = std::function<bool(const DataEvent&, const T::ContentInfo&)>;
  using Done = std::function<void(const DataEvent&, const Result&)>;

  Preloader(Engine& engine, std::string producer, std::size_t byteLimit, Select select,
            Done done = {});
  // Require a quiet interval after observed traffic before starting more work.
  Preloader(Engine& engine, std::string producer, std::size_t byteLimit, Select select,
            Done done, std::chrono::milliseconds resumeDelay);
  ~Preloader();
  Preloader(const Preloader&) = delete;
  Preloader& operator=(const Preloader&) = delete;

 private:
  struct Queue;
  Engine& engine;
  std::shared_ptr<Queue> queue;
  std::thread worker;
  std::size_t token;
};
}  // namespace SmartMet::Engine::Grid
