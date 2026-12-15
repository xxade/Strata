// The idempotent conversation cache's loader (docs/IDEMPOTENT_CACHE_MODE.md, branch idempotent-kv).
//
// Per-conversation load jobs over session_file_load_resume: the serve loop names the conversations it needs, a
// job loads its session file SSD->RAM, stopping at K/V layer boundaries when the gate (RAM) says stop, and
// CONTINUING from there on the next call - an interrupted load is not lost work.  That is the whole design: the
// job state IS the progress, there are no transient states, no queue of writers, no RAM gate that refuses a
// conversation - a short RAM just means the load stops where it stops and continues when the room is there.
//
// One job per path; the identity is part of the job (a file whose identity changed under a job fails it, so a
// model swap never restores another model's bytes into this one's state).  Jobs hold RAM (the layers parsed so
// far): `held_bytes` reports it, and the serve loop's gate must count it - the gate callback (limits.admit_part)
// is asked every part's size, exactly like session_file_load_resume's.
//
// The serve loop is the only loader of a path's job at a time (one request at a time, like the cache itself);
// the lock guards the job map for the monitor's progress reads, and a load runs on a COPY of the job so a
// drop() during a long read (a cancel) is honoured: the progress goes with the job.
#pragma once

#include "strata/core/conversation_file.hpp"

#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace strata::core {

class ConversationLoader {
public:
    enum class Outcome {
        Loaded,   // the whole image is in `out`; the job is gone
        Stopped,  // the gate (or the RAM preflight) stopped the load at a layer boundary; the job keeps the
                  // progress - call again to continue.  `out` is untouched.
        Failed,   // the file is corrupt, its identity changed, or the I/O failed: the job is gone, the caller
                  // drops the SSD entry (the prompt is read again)
    };

    // Load `path`'s conversation, continuing any earlier stopped job for it.  On Loaded, `out` holds the image
    // (the job's, moved) and the job is erased.  On Stopped/Failed the job's fate is as above; `error` says why
    // on every non-Loaded outcome.  `limits` is the read's limits - its admit/admit_part are the RAM gates.
    Outcome load(const std::string& path, const SessionFileIdentity& id, const SessionReadLimits& limits,
                 SavedConversation& out, std::string& error) {
        error.clear();
        Job job;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = jobs_.find(path);
            if (it == jobs_.end()) {
                jobs_.emplace(path, Job{id});
            } else if (it->second.id.model != id.model || it->second.id.config != id.config) {
                jobs_.erase(it);
                error = "the conversation's session file changed identity under its load job";
                return Outcome::Failed;
            }
            job = jobs_.at(path);   // the load works on a copy: a drop() during the long read is honoured below
        }
        std::string err;
        SessionStatus status;
        const bool ok = session_file_load_resume(path, id, job.st, err, limits, &status);
        std::lock_guard<std::mutex> lk(mu_);
        auto it = jobs_.find(path);
        if (it == jobs_.end()) {   // dropped mid-load (a cancel): the progress goes with the job
            if (ok) out = std::move(job.st.image);
            error = err;
            return ok ? Outcome::Loaded : Outcome::Stopped;
        }
        if (ok) {
            out = std::move(job.st.image);
            jobs_.erase(it);
            return Outcome::Loaded;
        }
        it->second = std::move(job);
        error = err;
        if (status.error == SessionError::memory) return Outcome::Stopped;   // a clean stop: the job keeps it
        jobs_.erase(it);                                                     // a real failure: the caller drops it
        return Outcome::Failed;
    }

    // The RAM a stopped job holds (the payload bytes parsed so far): the serve loop's gate counts it - a job's
    // partial layers are not free, and the next call's gate must see them.
    size_t held_bytes() const {
        std::lock_guard<std::mutex> lk(mu_);
        size_t n = 0;
        for (const auto& entry : jobs_) n += (size_t) entry.second.st.payload_done;
        return n;
    }
    size_t jobs() const {
        std::lock_guard<std::mutex> lk(mu_);
        return jobs_.size();
    }
    // The payload bytes a job for `path` has parsed (0: no job, none parsed) - progress for the monitor.
    size_t progress_bytes(const std::string& path) const {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = jobs_.find(path);
        return it == jobs_.end() ? 0 : (size_t) it->second.st.payload_done;
    }
    // Forget `path`'s job (the caller gave up on the conversation - a cancel, an entry dropped from the SSD
    // tier): its partial layers go with it.  True when a job was there.
    bool drop(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu_);
        return jobs_.erase(path) != 0;
    }
    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        jobs_.clear();
    }

private:
    struct Job {
        SessionFileIdentity id{};
        SessionLoadState st;
    };
    mutable std::mutex mu_;
    std::unordered_map<std::string, Job> jobs_;
};

} // namespace strata::core