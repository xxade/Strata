#pragma once
// include/strata/core/kv_stream_writer.hpp - the KV stream writer (phase A of the idempotent architecture,
// docs/IDEMPOTENT_ARCHITECTURE.md): persists snapshots of the live dialog's KV to the SSD tier continuously
// during generation, so the SSD copy is always fresh and a later evict or park never needs a write.
//
// Latest-wins, never clogged: the slot holds at most one pending image.  A push while the worker is busy or
// another image is pending REPLACES it (counted as dropped-obsolete) - a stale copy is worse than a late one,
// so there is no backlog by construction.  The image is built on the serve thread (a copy of the host pool,
// exactly as the park path builds it); the worker only persists the finished image, at low priority
// (spill_detail::lower_thread_priority), through the caller's put callback (ConversationSpill::put).
//
// At most two images are ever held (one in flight, one pending), like BackgroundWriter.  Once push() returns
// the writer owns the image; the caller does not touch it again.  The image is freed on the writer thread -
// ConversationBuffer's segment pool decides by pointer on the way back (conversation_buffer.hpp), so a
// cross-thread free is the designed case, and the pool is mutex-guarded (conversation_segment_pool.hpp).
//
// Single-dialog: one slot serves the one live dialog of the single-request design.  Keying by conv id is a
// later phase's concern (queued preloads); here the serve loop pushes one dialog at a time.

#include "strata/core/conversation_spill.hpp"   // SavedConversation, spill_detail::lower_thread_priority

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace strata::core {

/// Persists the live dialog's KV snapshots to the SSD tier on its own thread, latest-wins.  `put` runs on the
/// writer thread and persists one image into the SSD tier (ConversationSpill::put), returning its SSD serial
/// (0: failed).  The writer lowers this thread's priority before the first persist (best effort), so a steady
/// stream of expert reads or the serve loop is never starved by it.
class KvStreamWriter {
public:
    struct Stats {
        uint64_t pushes = 0;      // snapshots handed to the writer
        uint64_t persisted = 0;   // snapshots written to the SSD tier (serial != 0)
        uint64_t dropped = 0;     // pending images replaced before being written (obsolete)
        uint64_t failed = 0;      // writes that returned serial 0
    };

    explicit KvStreamWriter(std::function<uint64_t(const SavedConversation&, std::string&)> put)
        : put_(std::move(put)),
          th_([this] { spill_detail::lower_thread_priority(); run(); }) {}
    KvStreamWriter(const KvStreamWriter&) = delete;
    KvStreamWriter& operator=(const KvStreamWriter&) = delete;

    /// What is pending is not written (the process is going down); a write in flight finishes first.
    ~KvStreamWriter() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
            pending_.reset();
        }
        cv_.notify_all();
        th_.join();
    }

    /// Hands `image` to the writer.  Latest-wins: it replaces any image already pending (that one is counted as
    /// dropped-obsolete and freed).  Never blocks - the slot holds at most one image - so the serve loop is never
    /// held at a push.  After this returns the writer owns `image`.
    void push(SavedConversation image) {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stop_) return;
            if (pending_.has_value()) ++stats_.dropped;
            ++stats_.pushes;
            pending_.emplace(std::move(image));
            cv_.notify_one();
        }
    }

    /// Waits until the pending image (if any) is persisted and the slot is empty.
    void wait_idle() {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return stop_ || (!pending_.has_value() && !busy_); });
    }
    bool idle() const {
        std::lock_guard<std::mutex> lk(mu_);
        return !pending_.has_value() && !busy_;
    }
    Stats stats() const {
        std::lock_guard<std::mutex> lk(mu_);
        return stats_;
    }

private:
    void run() {
        std::unique_lock<std::mutex> lk(mu_);
        for (;;) {
            cv_.wait(lk, [&] { return stop_ || pending_.has_value(); });
            if (stop_) return;
            SavedConversation image = std::move(*pending_);
            pending_.reset();
            busy_ = true;
            lk.unlock();
            std::string err;
            uint64_t serial = 0;
            try { serial = put_(image, err); } catch (...) { serial = 0; }
            (void) err;
            lk.lock();
            if (serial != 0) ++stats_.persisted; else ++stats_.failed;
            busy_ = false;
            cv_.notify_all();   // (wait_idle; the image is freed here, on this thread)
        }
    }

    std::function<uint64_t(const SavedConversation&, std::string&)> put_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::optional<SavedConversation> pending_;
    bool busy_ = false, stop_ = false;
    Stats stats_;
    std::thread th_;   // (last: it starts once the rest exists)
};

}  // namespace strata::core
