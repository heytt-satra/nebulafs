#include "common.hpp"
#include <zstd.h>
namespace nebula {
class Disk final : public Chunks::Service {
  std::mutex mu;
  std::map<std::string, fs::path> roots{{"hot", env("HOT", "hot")},
                                        {"warm", env("WARM", "warm")},
                                        {"cold", env("COLD", "cold")}};
  std::map<std::string, Stat> index;
  std::map<std::string, uint64_t> bytes;
  std::string unpack(const Stat &s) {
    auto v = load_file(roots.at(s.tier()) / s.hash());
    if (s.tier() == "cold") {
      std::string raw(block, 0);
      auto n = ZSTD_decompress(raw.data(), raw.size(), v.data(), v.size());
      require(!ZSTD_isError(n), EIO);
      raw.resize(n);
      v.swap(raw);
    }
    require(sha(v) == s.hash(), EIO);
    return v;
  }
  void install(const std::string &h, const std::string &tier,
               const std::string &raw) {
    require(roots.contains(tier) && raw.size() <= block && sha(raw) == h,
            EINVAL);
    std::string encoded;
    if (tier == "cold") {
      encoded.resize(ZSTD_compressBound(raw.size()));
      auto n = ZSTD_compress(encoded.data(), encoded.size(), raw.data(),
                             raw.size(), 3);
      require(!ZSTD_isError(n), EIO);
      encoded.resize(n);
    } else
      encoded = raw;
    auto path = roots.at(tier) / h;
    durable(path, encoded);
    Stat fresh;
    fresh.set_tier(tier);
    fresh.set_hash(h);
    fresh.set_bytes(encoded.size());
    fresh.set_last(now());
    fresh.set_born(now());
    require(unpack(fresh) == raw, EIO);
    if (index.contains(h)) {
      auto &old = index.at(h);
      fresh.set_born(old.born());
      fresh.set_last(old.last());
      fresh.set_reads(old.reads());
      fresh.set_hits(old.hits());
      fresh.set_latency_us(old.latency_us());
      if (old.tier() != tier)
        fs::remove(roots.at(old.tier()) / h);
      bytes[old.tier()] -= old.bytes();
    }
    bytes[tier] += encoded.size();
    index[h] = fresh;
  }
  template <class F> Status action(ServerContext *c, const Chunk *q, F fn) {
    if (!auth(c))
      return {StatusCode::PERMISSION_DENIED, "key"};
    if (!valid(q->hash()))
      return {StatusCode::INVALID_ARGUMENT, "hash"};
    std::lock_guard lock(mu);
    try {
      fn(q->hash());
      return Status::OK;
    } catch (const Failure &e) {
      return {e.code == ENOENT   ? StatusCode::NOT_FOUND
              : e.code == ENOSPC ? StatusCode::RESOURCE_EXHAUSTED
                                 : StatusCode::DATA_LOSS,
              strerror(e.code)};
    } catch (const std::exception &e) {
      return {StatusCode::INTERNAL, e.what()};
    }
  }
  Status Put(ServerContext *c, const Chunk *q, Chunk *) override {
    return action(c, q, [&](auto &h) {
      require(sha(q->data()) == h, EINVAL);
      if (index.contains(h)) {
        try {
          unpack(index.at(h));
          return;
        } catch (const Failure &) {
        }
      }
      install(h, "hot", q->data());
    });
  }
  Status Get(ServerContext *c, const Chunk *q, Chunk *r) override {
    return action(c, q, [&](auto &h) {
      require(index.contains(h), ENOENT);
      auto &s = index.at(h);
      auto start = Clock::now();
      r->set_data(unpack(s));
      r->set_tier(s.tier());
      auto us = std::chrono::duration<double, std::micro>(Clock::now() - start)
                    .count();
      s.set_latency_us(s.latency_us() ? s.latency_us() * .8 + us * .2 : us);
      s.set_last(now());
      s.set_reads(s.reads() + 1);
    });
  }
  Status Report(ServerContext *c, const Chunk *q, Chunk *) override {
    return action(c, q, [&](auto &h) {
      require(index.contains(h), ENOENT);
      auto &s = index.at(h);
      s.set_hits(s.hits() + q->hits());
      s.set_last(now());
    });
  }
  Status Move(ServerContext *c, const Chunk *q, Chunk *) override {
    return action(c, q, [&](auto &h) {
      require(index.contains(h), ENOENT);
      auto &s = index.at(h);
      if (s.tier() != q->tier())
        install(h, q->tier(), unpack(s));
    });
  }
  Status List(ServerContext *c, const Request *q, Inventory *r) override {
    if (!auth(c))
      return {StatusCode::PERMISSION_DENIED, "key"};
    std::lock_guard lock(mu);
    for (auto &[tier, dir] : roots) {
      std::error_code ec;
      auto available = fs::space(dir, ec).available;
      (*r->mutable_free())[tier] = ec ? 0 : available;
      (*r->mutable_used())[tier] = bytes[tier];
    }
    for (auto it = index.upper_bound(q->after());
         it != index.end() && r->items_size() < 256; ++it)
      *r->add_items() = it->second;
    return Status::OK;
  }

public:
  Disk() {
    std::set<fs::path> paths;
    for (auto &[tier, root] : roots) {
      fs::create_directories(root);
      if (!paths.insert(fs::canonical(root)).second)
        throw std::runtime_error("distinct tier roots required");
      for (auto &e : fs::directory_iterator(root)) {
        auto h = e.path().filename().string();
        if (!valid(h) || !e.is_regular_file() || index.contains(h))
          continue;
        Stat s;
        s.set_hash(h);
        s.set_bytes(e.file_size());
        s.set_tier(tier);
        auto time = fs::file_time_type::clock::to_sys(e.last_write_time());
        s.set_last(std::chrono::duration_cast<std::chrono::nanoseconds>(
                       time.time_since_epoch())
                       .count());
        s.set_born(s.last());
        index[h] = s;
        bytes[tier] += s.bytes();
      }
    }
  }
};
} // namespace nebula
int main() {
  nebula::Disk d;
  nebula::run(d);
}
