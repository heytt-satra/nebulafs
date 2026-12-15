#pragma once
#include "common.hpp"
#include <condition_variable>
#include <deque>
#include <future>
#include <sys/file.h>
namespace nebula {
struct Metrics {
  std::atomic<uint64_t> ram_hits{}, ssd_hits{}, misses{}, evictions{},
      invalidations{}, corrupt{}, prefetches{}, writes{}, commits{}, waits{},
      errors{}, ram_bytes{}, ssd_bytes{}, dirty_bytes{}, remote_bytes{},
      fallbacks{};
  std::string text() const {
    std::ostringstream s;
#define METRIC(n) s << "nebulafs_" #n " " << n.load() << "\n"
    METRIC(ram_hits);
    METRIC(ssd_hits);
    METRIC(misses);
    METRIC(evictions);
    METRIC(invalidations);
    METRIC(corrupt);
    METRIC(prefetches);
    METRIC(writes);
    METRIC(commits);
    METRIC(waits);
    METRIC(errors);
    METRIC(ram_bytes);
    METRIC(ssd_bytes);
    METRIC(dirty_bytes);
    METRIC(remote_bytes);
    METRIC(fallbacks);
#undef METRIC
    return s.str();
  }
};
inline Metrics metrics;
struct Score {
  size_t size = 0;
  uint64_t count = 1, stamp = 0;
};
class Budget {
  std::map<std::string, Score> entries;
  uint64_t clock = 0, used = 0, capacity;
  bool lfu;
  std::atomic<uint64_t> &gauge;

public:
  Budget(uint64_t bytes, bool frequency, std::atomic<uint64_t> &stat)
      : capacity(bytes), lfu(frequency), gauge(stat) {}
  bool hit(const std::string &h) {
    auto it = entries.find(h);
    if (it == entries.end())
      return false;
    it->second.count++;
    it->second.stamp = ++clock;
    if (lfu && clock % 4096 == 0)
      for (auto &[_, s] : entries)
        s.count = (s.count + 1) / 2;
    return true;
  }
  void forget(const std::string &h) {
    auto it = entries.find(h);
    if (it == entries.end())
      return;
    used -= it->second.size;
    entries.erase(it);
    gauge = used;
  }
  template <class F> bool admit(const std::string &h, size_t bytes, F remove) {
    if (bytes > capacity || !capacity)
      return false;
    if (entries.contains(h))
      return true;
    while (used + bytes > capacity) {
      auto victim = std::min_element(
          entries.begin(), entries.end(), [&](auto &a, auto &b) {
            if (lfu && a.second.count != b.second.count)
              return a.second.count < b.second.count;
            return a.second.stamp < b.second.stamp;
          });
      auto key = victim->first;
      remove(key);
      forget(key);
      metrics.evictions++;
    }
    entries.emplace(h, Score{bytes, 1, ++clock});
    used += bytes;
    gauge = used;
    return true;
  }
};
class Cache {
  using Data = std::shared_ptr<const std::string>;
  std::mutex mu;
  // Collapse concurrent demand and read-ahead for the same hash, without
  // serializing unrelated RPCs behind the cache index mutex.
  std::array<std::mutex, 256> fills;
  std::map<std::string, Data> ram;
  std::map<std::string, uint64_t> hits;
  std::map<std::string, std::unique_ptr<Chunks::Stub>> nodes;
  fs::path dir = env("CACHE_DIR", "cache");
  int guard = -1;
  unsigned replicas = std::stoul(env("REPLICAS", "2"));
  bool lfu = env("POLICY", "lru") == "lfu";
  Budget memory{std::stoull(env("RAM_MIB", "64")) * block, lfu,
                metrics.ram_bytes};
  Budget ssd{std::stoull(env("SSD_MIB", "512")) * block, lfu,
             metrics.ssd_bytes};
  std::condition_variable cv;
  std::deque<std::string> queue;
  std::jthread worker;
  std::vector<Chunks::Stub *> owners(const std::string &h) {
    std::vector<std::pair<std::string, Chunks::Stub *>> v;
    for (auto &[name, p] : nodes)
      v.emplace_back(sha(h + "@" + name), p.get());
    std::sort(v.rbegin(), v.rend());
    std::vector<Chunks::Stub *> result;
    for (unsigned i = 0; i < replicas; i++)
      result.push_back(v[i].second);
    return result;
  }
  void forget_disk(const std::string &h) {
    std::error_code ec;
    fs::remove(dir / h, ec);
  }
  void promote(const std::string &h, const Data &data) {
    if (memory.admit(h, data->size(), [&](auto &victim) { ram.erase(victim); }))
      ram[h] = data;
  }
  void insert(const std::string &h, const Data &data) {
    std::lock_guard lock(mu);
    promote(h, data);
    if (ssd.hit(h))
      return;
    if (ssd.admit(h, data->size(),
                  [&](auto &victim) { forget_disk(victim); })) {
      // A cache crash can only lose clean bytes. Revalidate each disk hit.
      std::ofstream out(dir / h, std::ios::binary | std::ios::trunc);
      out.write(data->data(), data->size());
      out.close();
      if (!out) {
        ssd.forget(h);
        forget_disk(h);
      }
    }
  }
  void report() {
    std::map<std::string, uint64_t> batch;
    {
      std::lock_guard lock(mu);
      batch.swap(hits);
    }
    for (auto &[h, count] : batch) {
      if (worker.get_stop_token().stop_requested())
        return;
      Chunk q, r;
      q.set_hash(h);
      q.set_hits(count);
      for (auto stub : owners(h)) {
        ClientContext ctx;
        prepare(ctx, 150);
        stub->Report(&ctx, q, &r);
      }
    }
  }

public:
  Cache() {
    std::istringstream in(env("DISKS"));
    std::string name;
    while (std::getline(in, name, ',')) {
      auto pos = name.find('=');
      auto id = name.substr(0, pos);
      auto endpoint = pos == std::string::npos ? name : name.substr(pos + 1);
      if (id.empty() || endpoint.empty() || nodes.contains(id))
        throw std::runtime_error("missing or duplicate disk identity");
      nodes.emplace(id, Chunks::NewStub(channel(endpoint)));
    }
    if (!replicas || replicas > nodes.size() || replicas > 8 ||
        (!lfu && env("POLICY", "lru") != "lru"))
      throw std::runtime_error("check DISKS, REPLICAS and POLICY");
    fs::create_directories(dir);
    guard = open((dir / ".lock").c_str(), O_RDWR | O_CREAT, 0600);
    if (guard < 0 || flock(guard, LOCK_EX | LOCK_NB))
      throw std::runtime_error("cache already in use");
    for (auto &e : fs::directory_iterator(dir)) {
      auto h = e.path().filename().string();
      if (valid(h) && e.is_regular_file() &&
          !ssd.admit(h, e.file_size(), [&](auto &old) { forget_disk(old); }))
        forget_disk(h);
    }
    worker = std::jthread([this](std::stop_token stop) {
      auto next = Clock::now() + 1s;
      while (!stop.stop_requested()) {
        std::unique_lock lock(mu);
        cv.wait_until(lock, next,
                      [&] { return !queue.empty() || stop.stop_requested(); });
        if (stop.stop_requested())
          break;
        if (Clock::now() >= next) {
          lock.unlock();
          report();
          next = Clock::now() + 1s;
          continue;
        }
        if (queue.empty())
          continue;
        auto h = queue.front();
        queue.pop_front();
        lock.unlock();
        try {
          get(h, true);
        } catch (...) {
        }
      }
    });
  }
  ~Cache() {
    worker.request_stop();
    cv.notify_all();
    worker.join();
    close(guard);
  }
  Data get(const std::string &h, bool ahead = false) {
    require(valid(h), EIO);
    std::lock_guard fill(fills[std::hash<std::string>{}(h) % fills.size()]);
    {
      std::lock_guard lock(mu);
      if (memory.hit(h)) {
        if (!ahead) {
          metrics.ram_hits++;
          hits[h]++;
        }
        return ram.at(h);
      }
      if (ssd.hit(h)) {
        try {
          auto value = std::make_shared<const std::string>(load_file(dir / h));
          require(value->size() <= block && sha(*value) == h, EIO);
          if (!ahead) {
            metrics.ssd_hits++;
            hits[h]++;
          }
          promote(h, value);
          return value;
        } catch (const Failure &) {
          metrics.corrupt++;
          ssd.forget(h);
          forget_disk(h);
        }
      }
    }
    if (ahead)
      metrics.prefetches++;
    else
      metrics.misses++;
    for (auto *stub : owners(h)) {
      Chunk q, r;
      q.set_hash(h);
      ClientContext ctx;
      prepare(ctx);
      if (stub->Get(&ctx, q, &r).ok() && r.data().size() <= block &&
          sha(r.data()) == h) {
        metrics.remote_bytes += r.data().size();
        auto value =
            std::make_shared<const std::string>(std::move(*r.mutable_data()));
        insert(h, value);
        return value;
      }
      metrics.fallbacks++;
    }
    throw Failure{EIO};
  }
  std::string put(const std::string &value) {
    Chunk q;
    q.set_hash(sha(value));
    q.set_data(value);
    std::vector<std::future<bool>> futures;
    for (auto stub : owners(q.hash()))
      futures.push_back(std::async(std::launch::async, [stub, &q] {
        ClientContext ctx;
        prepare(ctx, 3500);
        Chunk out;
        return stub->Put(&ctx, q, &out).ok();
      }));
    for (auto &f : futures)
      require(f.get(), EIO);
    insert(q.hash(), std::make_shared<const std::string>(value));
    return q.hash();
  }
  void ahead(const std::string &h) {
    std::lock_guard lock(mu);
    if (queue.size() < 4 && !ram.contains(h) &&
        std::find(queue.begin(), queue.end(), h) == queue.end()) {
      queue.push_back(h);
      cv.notify_one();
    }
  }
};
} // namespace nebula
