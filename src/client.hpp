#pragma once
#include "cache.hpp"
#include <list>
namespace nebula {
using Id = uint64_t;
struct File {
  std::mutex mutex;
  Inode node;
  Clock::time_point until{}, started{};
  std::string fence;
  std::map<uint64_t, std::string> dirty;
  int error = 0;
};
class Client {
  std::unique_ptr<Namespace::Stub> meta =
      Namespace::NewStub(channel(env("META", "127.0.0.1:7700")));
  Cache cache;
  std::string me = random_id();
  std::mutex mu;
  std::map<Id, std::weak_ptr<File>> files;
  std::set<std::pair<Id, std::string>> locks;
  std::jthread flusher, renewer;
  const unsigned delay =
      std::min(2000UL, std::stoul(env("WRITEBACK_MS", "60")));
  const bool prefetch = env("READ_AHEAD", "1") != "0";
  void acquire(File &f) {
    if (f.error)
      throw Failure{f.error};
    if (!f.fence.empty())
      return;
    auto q = by_id(Op::BEGIN, f.node.id());
    q.set_owner(me);
    auto r = send(q, true);
    f.node = r.node();
    f.fence = r.fence();
    f.started = Clock::now();
    f.until = {};
  }
  std::string &edit(File &f, uint64_t index, bool whole = false) {
    auto it = f.dirty.find(index);
    if (it != f.dirty.end())
      return it->second;
    std::string bytes;
    auto ref = f.node.chunks().find(index);
    if (!whole && ref != f.node.chunks().end())
      bytes = *cache.get(ref->second);
    metrics.dirty_bytes += block;
    return f.dirty.emplace(index, std::move(bytes)).first->second;
  }
  void reset(File &f) {
    metrics.dirty_bytes -= f.dirty.size() * block;
    f.dirty.clear();
    f.fence.clear();
    f.until = {};
  }
  void abort(File &f, int code) {
    if (!f.fence.empty()) {
      auto q = by_id(Op::CANCEL, f.node.id());
      q.set_owner(me);
      q.set_fence(f.fence);
      try {
        send(q);
      } catch (...) {
      }
    }
    reset(f);
    f.error = code;
    metrics.errors++;
  }
  void publish(File &f) {
    if (f.error)
      throw Failure{f.error};
    if (f.fence.empty())
      return;
    try {
      for (auto &[i, bytes] : f.dirty)
        (*f.node.mutable_chunks())[i] = cache.put(bytes);
      auto q = by_id(Op::COMMIT, f.node.id());
      q.set_owner(me);
      q.set_fence(f.fence);
      *q.mutable_update() = f.node;
      f.node = send(q).node();
      reset(f);
      metrics.commits++;
    } catch (const Failure &e) {
      abort(f, e.code);
      throw;
    }
  }

public:
  static Op by_id(Op::Action action, Id id) {
    Op q;
    q.set_action(action);
    q.set_ino(id);
    return q;
  }
  static Op at(Op::Action action, const char *path) {
    Op q;
    q.set_action(action);
    if (path)
      q.set_path(path);
    return q;
  }
  Reply send(const Op &q, bool wait = false) {
    auto end = Clock::now() + 10s;
    for (;;) {
      ClientContext ctx;
      prepare(ctx);
      Reply r;
      auto st = meta->Apply(&ctx, q, &r);
      require(st.ok(), st.error_code() == StatusCode::PERMISSION_DENIED
                           ? EACCES
                           : EHOSTUNREACH);
      if (!r.error())
        return r;
      if (!wait || r.error() != EAGAIN || Clock::now() >= end)
        throw Failure{r.error()};
      ++metrics.waits;
      std::this_thread::sleep_for(5ms);
    }
  }
  Client() {
    flusher = std::jthread([this](std::stop_token stop) {
      while (!stop.stop_requested()) {
        std::this_thread::sleep_for(10ms);
        std::vector<std::shared_ptr<File>> snapshot;
        {
          std::lock_guard lock(mu);
          for (auto i = files.begin(); i != files.end();) {
            if (auto f = i->second.lock()) {
              snapshot.push_back(f);
              ++i;
            } else
              i = files.erase(i);
          }
        }
        for (auto &f : snapshot) {
          std::unique_lock lock(f->mutex, std::try_to_lock);
          if (lock && !f->fence.empty() &&
              Clock::now() - f->started >= std::chrono::milliseconds(delay)) {
            try {
              publish(*f);
            } catch (const Failure &) {
            }
          }
        }
      }
    });
    renewer = std::jthread([this](std::stop_token stop) {
      while (!stop.stop_requested()) {
        for (int i = 0; i < 30 && !stop.stop_requested(); i++)
          std::this_thread::sleep_for(100ms);
        std::set<std::pair<Id, std::string>> snapshot;
        {
          std::lock_guard lock(mu);
          snapshot = locks;
        }
        for (auto &[id, owner] : snapshot) {
          auto q = by_id(Op::RENEW, id);
          q.set_owner(owner);
          try {
            send(q);
          } catch (const Failure &e) {
            if (e.code == ESTALE) {
              std::lock_guard lock(mu);
              locks.erase({id, owner});
            } else
              ++metrics.errors;
          }
        }
      }
    });
  }
  ~Client() {
    flusher.request_stop();
    renewer.request_stop();
    flusher.join();
    renewer.join();
  }
  std::shared_ptr<File> file(const Inode &n) {
    std::lock_guard lock(mu);
    auto &weak = files[n.id()];
    if (auto f = weak.lock())
      return f;
    auto f = std::make_shared<File>();
    f->node = n;
    weak = f;
    return f;
  }
  void flush(File &f) {
    std::lock_guard lock(f.mutex);
    publish(f);
  }
  void resize(File &f, uint64_t length) {
    std::lock_guard lock(f.mutex);
    acquire(f);
    try {
      auto count = (length + block - 1) / block;
      if (length < f.node.size()) {
        std::vector<uint64_t> drop;
        for (auto &[i, _] : f.node.chunks())
          if (i >= count)
            drop.push_back(i);
        for (auto i : drop)
          f.node.mutable_chunks()->erase(i);
        auto first = f.dirty.lower_bound(count);
        metrics.dirty_bytes -= std::distance(first, f.dirty.end()) * block;
        f.dirty.erase(first, f.dirty.end());
        if (length % block && (f.node.chunks().contains(count - 1) ||
                               f.dirty.contains(count - 1)))
          edit(f, count - 1).resize(length % block);
      }
      f.node.set_size(length);
    } catch (const Failure &e) {
      abort(f, e.code);
      throw;
    }
    publish(f);
  }
  int write(File &f, const char *data, size_t size, uint64_t pos, bool append,
            bool sync) {
    std::lock_guard lock(f.mutex);
    acquire(f);
    if (append)
      pos = f.node.size();
    size_t left = size;
    try {
      while (left) {
        auto idx = pos / block, offset = pos % block,
             n = std::min(left, block - offset);
        auto &bytes = edit(f, idx, n == block);
        if (bytes.size() < offset + n)
          bytes.resize(offset + n);
        memcpy(bytes.data() + offset, data, n);
        data += n;
        left -= n;
        pos += n;
      }
      f.node.set_size(std::max(f.node.size(), pos));
      f.node.set_mtime(now());
      metrics.writes++;
    } catch (const Failure &e) {
      abort(f, e.code);
      throw;
    }
    if (sync || !delay || f.dirty.size() >= 8 ||
        Clock::now() - f.started >= std::chrono::milliseconds(delay))
      publish(f);
    return size;
  }
  int read(File &f, char *data, size_t size, uint64_t pos) {
    std::lock_guard lock(f.mutex);
    if (f.error)
      throw Failure{f.error};
    if (f.fence.empty() && Clock::now() >= f.until) {
      auto start = Clock::now();
      auto n = send(by_id(Op::READ, f.node.id()), true).node();
      if (f.node.generation() != n.generation())
        metrics.invalidations++;
      f.node = std::move(n);
      f.until = start + reader_ttl - 5ms;
    }
    if (pos >= f.node.size())
      return 0;
    size = std::min<uint64_t>(size, f.node.size() - pos);
    size_t left = size;
    memset(data, 0, size);
    while (left) {
      size_t idx = pos / block, offset = pos % block,
             n = std::min(left, block - offset);
      auto copy = [&](const std::string &bytes) {
        if (bytes.size() > offset)
          memcpy(data, bytes.data() + offset,
                 std::min(n, bytes.size() - offset));
      };
      if (auto it = f.dirty.find(idx); it != f.dirty.end())
        copy(it->second);
      else if (auto it = f.node.chunks().find(idx); it != f.node.chunks().end())
        copy(*cache.get(it->second));
      if (prefetch && offset < block / 2 && offset + n >= block / 2) {
        auto next = f.node.chunks().find(idx + 1);
        if (next != f.node.chunks().end() && !f.dirty.contains(idx + 1))
          cache.ahead(next->second);
      }
      data += n;
      pos += n;
      left -= n;
    }
    return size;
  }
  LockRange locking(Id id, uint64_t owner, LockRange region, bool test,
                    bool blocking) {
    auto q = by_id(test ? Op::TEST_LOCK : Op::LOCK, id);
    q.set_owner(me + "/" + (region.flock() ? "f" : "p") +
                std::to_string(owner));
    *q.mutable_region() = region;
    for (;;) {
      try {
        auto r = send(q);
        if (!test) {
          std::lock_guard lock(mu);
          if (region.type() != F_UNLCK)
            locks.insert({id, q.owner()});
          else if (!region.start() && region.end() == UINT64_MAX)
            locks.erase({id, q.owner()});
        }
        return r.conflict();
      } catch (const Failure &e) {
        if (!blocking || e.code != EAGAIN)
          throw;
        std::this_thread::sleep_for(20ms);
      }
    }
  }
};
} // namespace nebula
