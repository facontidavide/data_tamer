#include "data_tamer_v2/data_sink.hpp"
#include "snapshot_pool.hpp"
#include "realtime_sanitizer.hpp"
#include "spin_pause.hpp"
#include "thread_name.hpp"
#include "waiter_count.hpp"

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace DataTamer2
{
namespace
{
constexpr uint64_t kClosed = uint64_t{ 1 } << 63;
// Rounds over the attached queues in one delivery pass, before the worker looks
// again for attachments that came or went.
constexpr size_t kRoundsPerPass = 64;

// How long an idle worker keeps polling for a push before it marks itself
// asleep. While it polls, a push costs the snapshot thread an increment and a
// load; once it sleeps, the next push also releases the semaphore, a futex wake on
// the snapshot thread. 20 us covers the snapshots one control tick takes of
// several channels (each a few microseconds of serialization apart), so such a
// burst costs at most one wake. The price is up to 20 us of one core per idle
// transition of the worker: 2 % of a core for a worker woken once per 1 kHz
// tick.
constexpr std::chrono::microseconds kSpinBeforeSleep{ 20 };

// Wakes the worker thread without a lock. post() costs one atomic increment and
// one load; only the post() that finds the worker asleep releases the semaphore
// (one futex wake). The worker sleeps on the semaphore's own counter, not with
// std::atomic::wait: with libstdc++ 13 on Linux (_GLIBCXX_HAVE_PLATFORM_WAIT)
// that is a bare futex wait, outside the address-hashed waiter table that
// std::atomic::wait shares between addresses, so the channel epoch's
// notify_all() on the snapshot path never finds the sleeping worker in its
// bucket and stays a load, and release() takes no lock. Other standard
// libraries, or targets without a platform wait (where libstdc++'s release()
// takes the waiter pool mutex), are correct but were not analysed for the
// real-time path.
class WorkerWake
{
public:
  void post()
  {
    if(signal())
    {
      release();
    }
  }

  // post() up to the system call: true if it found the worker asleep and took its
  // sleep, whose release() the caller then owes. The worker stays in acquire() until
  // that release(), so its thread cannot be joined before it.
  [[nodiscard]] bool signal()
  {
    // seq_cst on both sides: either sleep() sees this increment, or this load
    // sees `sleeping` set and the release wakes it.
    sequence_.fetch_add(1, std::memory_order_seq_cst);
    return sleeping_.load(std::memory_order_seq_cst) &&
           sleeping_.exchange(false, std::memory_order_seq_cst);
  }

  // Wakes the worker whose sleep signal() took: one futex wake. Once its counter
  // increment lets the worker go, libstdc++'s release() touches the semaphore only by
  // address (the futex call), so a stop() that joins the worker can free it meanwhile.
  void release() { semaphore_.release(); }

  [[nodiscard]] uint32_t observe() const
  {
    return sequence_.load(std::memory_order_seq_cst);
  }

  // Worker only: polls for kSpinBeforeSleep. True if signal() (or post()) ran
  // after observe() returned `observed`.
  [[nodiscard]] bool spin(uint32_t observed) const
  {
    const auto deadline = std::chrono::steady_clock::now() + kSpinBeforeSleep;
    for(uint32_t polls = 1;; ++polls)
    {
      if(observe() != observed)
      {
        return true;
      }
      details::spinPause();
      // Reading the clock (vDSO, no syscall) every 64 polls keeps it cheap.
      if(polls % 64 == 0 && std::chrono::steady_clock::now() >= deadline)
      {
        return false;
      }
    }
  }

  // Blocks unless signal() (or post()) ran after observe() returned `observed`.
  void sleep(uint32_t observed)
  {
    sleeping_.store(true, std::memory_order_seq_cst);
    if(sequence_.load(std::memory_order_seq_cst) != observed &&
       sleeping_.exchange(false, std::memory_order_seq_cst))
    {
      return;  // withdrawn before any signal() saw it
    }
    // Either nothing was signalled since `observed`, or a signal() took
    // `sleeping`, and its caller releases (or released) the semaphore: one release
    // per sleep.
    semaphore_.acquire();
  }

private:
  std::atomic<uint32_t> sequence_{ 0 };
  std::atomic<bool> sleeping_{ false };
  std::binary_semaphore semaphore_{ 0 };
};
}  // namespace

//---------------- SnapshotRef ----------------

SnapshotRef::SnapshotRef(std::shared_ptr<SnapshotPool> pool, PoolSlot* slot)
  : pool_(std::move(pool)), slot_(slot)
{}

SnapshotRef::SnapshotRef(SnapshotRef&& other) noexcept
  : pool_(std::move(other.pool_)), slot_(other.slot_)
{
  other.slot_ = nullptr;
}

SnapshotRef& SnapshotRef::operator=(SnapshotRef&& other) noexcept
{
  if(this != &other)
  {
    reset();
    pool_ = std::move(other.pool_);
    slot_ = other.slot_;
    other.slot_ = nullptr;
  }
  return *this;
}

SnapshotRef::~SnapshotRef()
{
  reset();
}

SnapshotRef SnapshotRef::clone() const
{
  if(slot_)
  {
    SnapshotPool::addRef(slot_);
  }
  return SnapshotRef(pool_, slot_);
}

void SnapshotRef::reset()
{
  if(slot_)
  {
    SnapshotPool::release(slot_);
    slot_ = nullptr;
  }
  pool_.reset();
}

const Snapshot& SnapshotRef::operator*() const
{
  return slot_->snapshot;
}

const Snapshot* SnapshotRef::operator->() const
{
  return &slot_->snapshot;
}

//---------------- SinkWorker ----------------

/// Single-producer single-consumer ring of one channel on one worker. The
/// producer is the thread taking a snapshot of the channel (tryPush), one at a time
/// under the channel's write mutex; the consumer is whoever holds store_mutex (the
/// worker thread or drain()).
struct SinkWorker::Attachment
{
  // One entry more than the capacity: an empty entry tells a full ring from an
  // empty one, without a division on the push path.
  explicit Attachment(size_t capacity)
    : size(capacity + 1), entries(std::make_unique<SnapshotRef[]>(capacity + 1))
  {}

  [[nodiscard]] size_t advance(size_t index) const
  {
    return index + 1 == size ? 0 : index + 1;
  }

  // Producer only.
  [[nodiscard]] bool full()
  {
    const size_t after = advance(tail.load(std::memory_order_relaxed));
    if(after == cached_head)
    {
      cached_head = head.load(std::memory_order_acquire);
    }
    return after == cached_head;
  }

  // Producer only.
  bool push(SnapshotRef&& snapshot)
  {
    if(full())
    {
      return false;
    }
    const size_t at = tail.load(std::memory_order_relaxed);
    entries[at] = std::move(snapshot);  // the entry is empty: nothing is freed
    tail.store(advance(at), std::memory_order_release);
    return true;
  }

  // Consumer only. `depth` is the number of entries queued before this pop, as
  // far as the cached producer position shows.
  bool pop(SnapshotRef& out, size_t& depth)
  {
    const size_t at = head.load(std::memory_order_relaxed);
    if(at == cached_tail)
    {
      cached_tail = tail.load(std::memory_order_acquire);
      if(at == cached_tail)
      {
        return false;
      }
    }
    // From the cached tail, refreshed whenever the ring ran empty: no extra
    // atomic load, and it sees every batch the producer left.
    depth = cached_tail >= at ? cached_tail - at : cached_tail + size - at;
    out = std::move(entries[at]);
    head.store(advance(at), std::memory_order_release);
    return true;
  }

  [[nodiscard]] bool empty() const
  {
    return head.load(std::memory_order_acquire) == tail.load(std::memory_order_acquire);
  }

  // Read-mostly line: written once, or once by detach().
  const size_t size;
  std::unique_ptr<SnapshotRef[]> entries;
  // Set by detach(), after the channel's last push.
  std::atomic<bool> detached{ false };
  // Consumer line: what the deliverer writes on every pop.
  alignas(64) std::atomic<size_t> head{ 0 };
  size_t cached_tail = 0;
  // Producer line, alone (the alignment pads the struct to whole lines).
  alignas(64) std::atomic<size_t> tail{ 0 };
  size_t cached_head = 0;
};

struct SinkWorker::Pimpl
{
  explicit Pimpl(std::unique_ptr<DataSink> owned) : sink(std::move(owned)) {}

  // Names the calling thread as the deliverer while it holds store_mutex, the only
  // thread that runs sink callbacks.
  struct DelivererMark
  {
    explicit DelivererMark(Pimpl& p) : id(p.deliverer)
    {
      id.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }
    ~DelivererMark() { id.store(std::thread::id{}, std::memory_order_relaxed); }
    DelivererMark(const DelivererMark&) = delete;
    DelivererMark& operator=(const DelivererMark&) = delete;
    std::atomic<std::thread::id>& id;
  };

  // handoff_mutex, then store_mutex: how every caller other than the worker
  // thread enters the store. Holding handoff while it waits for store_mutex
  // keeps the worker, which releases handoff once it holds store_mutex, from
  // barging back in after its current pass.
  struct StoreLock
  {
    explicit StoreLock(Pimpl& p) : handoff(p.handoff_mutex), store(p.store_mutex), mark(p)
    {}
    std::lock_guard<std::mutex> handoff;
    std::lock_guard<std::mutex> store;
    DelivererMark mark;
  };

  // True on the thread that runs this worker's callbacks right now: only the
  // deliverer itself can read its own id here.
  [[nodiscard]] bool isDeliverer() const
  {
    return deliverer.load(std::memory_order_relaxed) == std::this_thread::get_id();
  }

  // An operation that waits for this worker's store would wait for its own callback.
  void throwIfDeliverer(const char* operation) const
  {
    if(isDeliverer())
    {
      throw std::logic_error(std::string(operation) + " called from a callback of the "
                                                      "sink it would wait for");
    }
  }

  // What one delivery pass reports to its caller.
  struct Pass
  {
    // The last round over the queues found them all empty, and no queue was
    // attached during the pass.
    bool complete = false;
    // The wake sequence read before that last round: a push the round missed
    // posted after it.
    uint32_t observed = 0;
  };

  void recordError(const char* what)
  {
    std::lock_guard lock(error_mutex);
    last_error = what;
    // After the message: a reader that sees this count finds a message at least
    // as recent.
    errors.fetch_add(1, std::memory_order_relaxed);
  }

  // Runs a sink callback; a throw is counted (errors(), lastError()) instead of
  // propagating.
  template <typename Callback>
  void guarded(Callback&& callback)
  {
    try
    {
      std::forward<Callback>(callback)();
    }
    catch(const std::exception& e)
    {
      recordError(e.what());
    }
    catch(...)
    {
      recordError("unknown exception");
    }
  }

  // Caller holds store_mutex, the only writer: a plain load and store do.
  void noteDepth(size_t depth)
  {
    if(depth > queue_high_water.load(std::memory_order_relaxed))
    {
      queue_high_water.store(depth, std::memory_order_relaxed);
    }
  }

  // Caller holds store_mutex.
  void deliver()
  {
    guarded([this] {
      sink->onSnapshot(current_ref);
      delivered.fetch_add(1, std::memory_order_relaxed);
    });
    current_ref.reset();
  }

  // The sink's onStop(), once per stop, serialized with the other callbacks.
  void finishSink()
  {
    StoreLock lock(*this);
    if(!sink_running)
    {
      return;  // stopped already, and not started since
    }
    sink_running = false;
    guarded([this] { sink->onStop(); });
  }

  // One delivery pass; caller holds store_mutex. Allocates only when more
  // queues are attached than in any earlier pass (pass_list grows).
  Pass deliverPass()
  {
    {
      std::lock_guard lock(attachments_mutex);
      for(const auto& attachment : attachments)
      {
        pass_list.push_back(attachment.get());
      }
    }
    // Detached queues first, oldest first, each to the end (nothing is pushed
    // into them any more): their channel may already publish into a newer
    // queue on this worker, and per-channel order puts those snapshots after
    // these. removeDataSink() detaches under the channel's control mutex
    // before a later addDataSink() attaches, and attach() takes
    // attachments_mutex, so a newer queue in pass_list implies that its
    // predecessors read as detached here. A queue detached later in this pass
    // has no successor in pass_list, so serving it in the round robin below
    // keeps the order too.
    size_t depth = 0;
    for(Attachment* attachment : pass_list)
    {
      if(attachment->detached.load(std::memory_order_acquire))
      {
        while(attachment->pop(current_ref, depth))
        {
          noteDepth(depth);
          deliver();
        }
      }
    }
    // Round robin, one entry per queue and round, until a round finds every
    // queue empty. Each round reads the wake sequence first. A push stores its
    // tail (release) before its signal() increments the sequence (seq_cst), so
    // a round whose read saw that increment also sees the entry: a push that
    // the last, empty round missed posted after `observed`, and spin() or
    // sleep() return at once instead of a second pass checking for it.
    Pass pass;
    bool empty_round = false;
    for(size_t round = 0; round < kRoundsPerPass && !empty_round; ++round)
    {
      pass.observed = wake.observe();
      empty_round = true;
      for(Attachment* attachment : pass_list)
      {
        if(attachment->pop(current_ref, depth))
        {
          noteDepth(depth);
          deliver();
          empty_round = false;
        }
      }
    }
    std::lock_guard lock(attachments_mutex);
    // Only attach() adds and only a pass removes: a longer list means a queue
    // attached after pass_list was taken, which the empty round did not look
    // at although its pushes may have posted before `observed`.
    pass.complete = empty_round && attachments.size() == pass_list.size();
    pass_list.clear();
    // detach() comes after the channel's last push, so detached and empty
    // means drained: free those queues.
    std::erase_if(attachments, [](const std::unique_ptr<Attachment>& attachment) {
      return attachment->detached.load(std::memory_order_acquire) && attachment->empty();
    });
    return pass;
  }

  void startThread()
  {
    thread = std::jthread([this](std::stop_token stop) {
      details::setCurrentThreadName("dt_sink_worker");
      while(!stop.stop_requested())
      {
        Pass pass;
        {
          std::unique_lock handoff(handoff_mutex);
          std::unique_lock lock(store_mutex);
          handoff.unlock();
          DelivererMark mark(*this);
          pass = deliverPass();
        }
        // An incomplete pass runs again at once. joinThread() requests the
        // stop before its post(): a post() before `observed` makes the stop
        // visible here, a later one ends spin() or sleep().
        if(pass.complete && !stop.stop_requested() && !wake.spin(pass.observed))
        {
          wake.sleep(pass.observed);
        }
      }
    });
  }

  void joinThread()
  {
    if(thread.joinable())
    {
      thread.request_stop();
      wake.post();
      thread.join();
    }
  }

  // stop() past its checks; the caller holds lifecycle_mutex.
  void stopDelivery()
  {
    admission.fetch_or(kClosed, std::memory_order_acq_rel);
    {
      // Wait until every admitted push has finished: block on the counter instead
      // of spinning, registered before the first read.
      details::WaiterCount::Scope waiting(stoppers);
      for(auto state = admission.load(std::memory_order_seq_cst); (state & ~kClosed) != 0;
          state = admission.load(std::memory_order_seq_cst))
      {
        admission.wait(state, std::memory_order_seq_cst);
      }
    }
    joinThread();
    drainQueues();
    finishSink();
  }

  // drain() past its check.
  void drainQueues()
  {
    StoreLock lock(*this);
    // A complete pass ends with a round that found every queue empty, so what
    // was pushed before the call has been delivered.
    while(!deliverPass().complete)
    {
    }
  }

  // First member, destroyed last: after the thread and every queued snapshot.
  std::unique_ptr<DataSink> sink;
  // Worker side: written by whoever delivers.
  std::mutex handoff_mutex;
  std::mutex store_mutex;
  std::atomic<std::thread::id> deliverer{};  // see DelivererMark
  SnapshotRef current_ref;                   // store_mutex
  // store_mutex: false from onStop() until start().
  bool sink_running = true;
  // The owned queues, attached and detached-but-not-yet-drained, oldest first.
  // Leaf lock: taken under store_mutex and under LogChannel's control mutex,
  // never the reverse.
  std::mutex attachments_mutex;
  std::vector<std::unique_ptr<Attachment>> attachments;
  // store_mutex: the queues of the current pass, walked without
  // attachments_mutex. Cleared after each pass, its capacity kept.
  std::vector<Attachment*> pass_list;
  std::atomic<uint64_t> delivered{ 0 };         // onSnapshot() returned
  std::atomic<uint64_t> queue_high_water{ 0 };  // see SinkWorker::queueHighWater()
  std::atomic<uint64_t> errors{ 0 };
  std::mutex error_mutex;
  std::string last_error;
  std::mutex lifecycle_mutex;  // serializes stop() and start()
  std::jthread thread;         // its stop token replaces a run flag
  Delivery delivery = Delivery::Threaded;
  // Written by every push, each on a line of its own (the alignment pads the
  // struct to whole lines). Signalled by every push, posted by detach() and stop().
  alignas(64) WorkerWake wake;
  alignas(64) std::atomic<uint64_t> admission{ 0 };
  details::WaiterCount stoppers;  // stop() calls waiting for admitted pushes
};

SinkWorker::SinkWorker(std::unique_ptr<DataSink> sink, Delivery delivery)
{
  if(!sink)
  {
    throw std::invalid_argument("SinkWorker: null sink");
  }
  _p = std::make_unique<Pimpl>(std::move(sink));
  _p->delivery = delivery;
  if(delivery == Delivery::Threaded)
  {
    _p->startThread();
  }
}

SinkWorker::~SinkWorker()
{
  if(!_p->isDeliverer())
  {
    stop();
    return;
  }
  // The last reference was dropped inside a callback of the sink, which stop() would
  // wait for. A thread of its own finishes the stop once the callback has returned,
  // then frees the state and the sink.
  Pimpl* p = _p.release();
  try
  {
    std::thread([p] {
      {
        std::lock_guard lifecycle(p->lifecycle_mutex);
        p->stopDelivery();
      }
      delete p;
    }).detach();
  }
  catch(...)
  {
    // No thread could be started: keep the state allocated rather than deadlock.
  }
}

DataSink& SinkWorker::sink()
{
  return *_p->sink;
}

const DataSink& SinkWorker::sink() const
{
  return *_p->sink;
}

SinkWorker::Attachment* SinkWorker::attach(size_t capacity)
{
  auto attachment = std::make_unique<Attachment>(capacity);
  Attachment* attached = attachment.get();
  std::lock_guard lock(_p->attachments_mutex);
  _p->attachments.push_back(std::move(attachment));  // appended: oldest first
  return attached;
}

void SinkWorker::detach(Attachment* attachment) noexcept
{
  attachment->detached.store(true, std::memory_order_release);
  _p->wake.post();  // the worker delivers what is left and frees the queue
}

bool SinkWorker::isFull(Attachment& attachment) noexcept
{
  return attachment.full();
}

SinkWorker::Push SinkWorker::tryPush(Attachment& attachment, SnapshotRef&& snapshot)
{
  // Announce first, check second: a transient increment on a closed sink is
  // withdrawn at once, and stop() waits for it like any other.
  struct AdmissionGuard
  {
    std::atomic<uint64_t>& admission;
    details::WaiterCount& stoppers;
    ~AdmissionGuard()
    {
      // stop() waits only after its fetch_or(kClosed). A decrement that reads
      // kClosed clear precedes that fetch_or in the counter's modification
      // order, so the loads stop() makes afterwards see it already: only a
      // decrement that reads kClosed set can have a waiter to wake.
      if(admission.fetch_sub(1, std::memory_order_seq_cst) & kClosed)
      {
        stoppers.notifyIfWaiting(admission);  // no futex call unless a stop() waits
      }
    }
  } guard{ _p->admission, _p->stoppers };
  if(_p->admission.fetch_add(1, std::memory_order_acq_rel) & kClosed)
  {
    return Push::refused;
  }
  // A failed push leaves snapshot intact; its owner releases it once.
  if(!attachment.push(std::move(snapshot)))
  {
    return Push::refused;
  }
  return _p->wake.signal() ? Push::wake_owed : Push::queued;
}

void SinkWorker::wake(Pimpl& target) noexcept
{
  const details::AllowedRealTimeCall allowed;  // the futex wake of a sleeping worker
  target.wake.release();
}

void SinkWorker::addSchema(const Schema& schema)
{
  _p->throwIfDeliverer("LogChannel::startLogging() or addDataSink()");
  Pimpl::StoreLock lock(*_p);
  _p->sink->onSchema(schema);
}

void SinkWorker::throwIfDelivering(const char* operation) const
{
  _p->throwIfDeliverer(operation);
}

void SinkWorker::stop()
{
  auto& p = *_p;  // a callback may destroy this worker meanwhile: see ~SinkWorker()
  p.throwIfDeliverer("SinkWorker::stop()");
  std::lock_guard lifecycle(p.lifecycle_mutex);
  p.stopDelivery();
}

void SinkWorker::start()
{
  auto& p = *_p;  // see stop()
  p.throwIfDeliverer("SinkWorker::start()");
  std::lock_guard lifecycle(p.lifecycle_mutex);
  {
    Pimpl::StoreLock lock(p);
    if(!p.sink_running)
    {
      p.sink_running = true;  // the next stop() calls onStop() again
      p.guarded([&p] { p.sink->onStart(); });
    }
  }
  if(p.delivery == Delivery::Threaded && !p.thread.joinable())
  {
    p.startThread();
  }
  p.admission.fetch_and(~kClosed, std::memory_order_release);
}

void SinkWorker::drain()
{
  auto& p = *_p;  // see stop()
  p.throwIfDeliverer("SinkWorker::drain()");
  p.drainQueues();
}

uint64_t SinkWorker::delivered() const noexcept DATA_TAMER_NONBLOCKING
{
  return _p->delivered.load(std::memory_order_relaxed);
}

uint64_t SinkWorker::queueHighWater() const noexcept DATA_TAMER_NONBLOCKING
{
  return _p->queue_high_water.load(std::memory_order_relaxed);
}

uint64_t SinkWorker::errors() const noexcept DATA_TAMER_NONBLOCKING
{
  return _p->errors.load(std::memory_order_relaxed);
}

std::string SinkWorker::lastError() const
{
  std::lock_guard lock(_p->error_mutex);
  return _p->last_error;
}

}  // namespace DataTamer2
