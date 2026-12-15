#include "common.hpp"
#include <limits>
#include <rocksdb/db.h>
#include <sys/statvfs.h>
namespace nebula {
using Id = uint64_t;
struct Hold {
  LockRange range;
  Clock::time_point expires;
};
struct State {
  Clock::time_point readers{}, expires{}, writer_waiting{};
  std::string owner, fence;
  std::vector<Hold> locks;
  void expire() {
    auto t = Clock::now();
    if (t >= expires) {
      owner.clear();
      fence.clear();
    }
    std::erase_if(locks, [&](auto &l) { return l.expires <= t; });
  }
};
class Metadata final : public Namespace::Service {
  std::unique_ptr<rocksdb::DB> db;
  std::mutex mutex;
  std::map<Id, State> states;
  Id next = 2;
  std::string root = env("META_ROOT", "metadata");
  Clock::time_point lock_grace{};
  static std::string key(Id i) { return "i/" + std::to_string(i); }
  std::string get(const std::string &k) {
    std::string value;
    auto s = db->Get({}, k, &value);
    require(s.ok() || s.IsNotFound(), EIO);
    return value;
  }
  Inode node(Id id) {
    auto v = get(key(id));
    require(!v.empty(), ESTALE);
    Inode n;
    require(n.ParseFromString(v), EIO);
    return n;
  }
  static void put(rocksdb::WriteBatch &b, const Inode &n) {
    b.Put(key(n.id()), n.SerializeAsString());
  }
  void sync(rocksdb::WriteBatch &b) {
    rocksdb::WriteOptions opt;
    opt.sync = true;
    require(db->Write(opt, &b).ok(), EIO);
  }
  Inode resolve(const std::string &path, Id reject = 0) {
    require(path.starts_with('/'), EINVAL);
    auto n = node(1);
    std::istringstream in(path);
    std::string part;
    while (std::getline(in, part, '/')) {
      if (part.empty())
        continue;
      require(part != "." && part != "..", EINVAL);
      require(S_ISDIR(n.mode()), ENOTDIR);
      auto it = n.children().find(part);
      require(it != n.children().end(), ENOENT);
      n = node(it->second);
      require(n.id() != reject, EINVAL);
    }
    return n;
  }
  std::pair<Inode, std::string> parent(const std::string &path, Id reject = 0) {
    auto slash = path.rfind('/');
    require(slash != std::string::npos && path != "/", EBUSY);
    auto name = path.substr(slash + 1);
    require(!name.empty() && name != "." && name != "..", EINVAL);
    require(name.size() <= 255, ENAMETOOLONG);
    auto p = resolve(path.substr(0, slash + 1), reject);
    require(S_ISDIR(p.mode()), ENOTDIR);
    return {p, name};
  }
  static void touch(Inode &n) {
    n.set_mtime(now());
    n.set_ctime(n.mtime());
  }
  static void detached(Inode &n) {
    n.set_links(0);
    n.set_ctime(now());
  }
  void change(const Op &q, Reply &r) {
    auto [p, name] = parent(q.path());
    auto &children = *p.mutable_children();
    auto it = children.find(name);
    rocksdb::WriteBatch b;
    if (q.action() == Op::CREATE || q.action() == Op::MKDIR) {
      require(it == children.end(), EEXIST);
      bool dir = q.action() == Op::MKDIR;
      Inode n;
      n.set_id(next++);
      n.set_mode((dir ? S_IFDIR : S_IFREG) | (q.mode() & 07777));
      n.set_uid(q.uid());
      n.set_gid(q.gid());
      n.set_generation(1);
      n.set_links(dir ? 2 : 1);
      touch(n);
      if (dir)
        p.set_links(p.links() + 1);
      children[name] = n.id();
      put(b, n);
      b.Put("next", std::to_string(next));
      *r.mutable_node() = n;
    } else {
      require(it != children.end(), ENOENT);
      auto n = node(it->second);
      bool dir = S_ISDIR(n.mode());
      if (q.action() == Op::RENAME) {
        require((q.flags() & ~1U) == 0, EINVAL);
        auto [other, newname] = parent(q.dest(), dir ? n.id() : 0);
        if (q.dest() == q.path())
          return;
        bool same = other.id() == p.id();
        auto &to = same ? p : other;
        auto &targets = *to.mutable_children();
        auto dest = targets.find(newname);
        if (dest != targets.end()) {
          require(!(q.flags() & 1), EEXIST);
          auto victim = node(dest->second);
          require(dir == bool(S_ISDIR(victim.mode())), dir ? ENOTDIR : EISDIR);
          require(victim.children().empty(), ENOTEMPTY);
          detached(victim);
          put(b, victim);
          if (dir)
            to.set_links(to.links() - 1);
        }
        children.erase(name);
        targets[newname] = n.id();
        n.set_ctime(now());
        if (!same) {
          if (dir) {
            p.set_links(p.links() - 1);
            to.set_links(to.links() + 1);
          }
          touch(to);
          put(b, to);
        }
      } else {
        require(dir == (q.action() == Op::RMDIR), dir ? EISDIR : ENOTDIR);
        require(n.children().empty(), ENOTEMPTY);
        children.erase(name);
        detached(n);
        if (dir)
          p.set_links(p.links() - 1);
      }
      put(b, n);
    }
    touch(p);
    put(b, p);
    sync(b);
  }
  static bool overlap(const LockRange &a, const LockRange &b) {
    return a.flock() == b.flock() && a.end() >= b.start() &&
           a.start() <= b.end();
  }
  void locking(State &s, const Op &q, Reply &r) {
    auto region = q.region();
    region.set_owner(q.owner());
    require(!q.owner().empty() && region.end() >= region.start(), EINVAL);
    if (q.action() == Op::RENEW) {
      bool held = false;
      for (auto &l : s.locks)
        if (l.range.owner() == q.owner()) {
          l.expires = Clock::now() + lock_ttl;
          held = true;
        }
      require(held, ESTALE);
      return;
    }
    require(Clock::now() >= lock_grace, EAGAIN);
    if (region.type() != F_UNLCK)
      for (auto &l : s.locks) {
        auto &other = l.range;
        if (other.owner() != q.owner() && overlap(other, region) &&
            (other.type() == F_WRLCK || region.type() == F_WRLCK)) {
          if (q.action() == Op::TEST_LOCK) {
            *r.mutable_conflict() = other;
            return;
          }
          throw Failure{EAGAIN};
        }
      }
    if (q.action() == Op::TEST_LOCK) {
      r.mutable_conflict()->set_type(F_UNLCK);
      return;
    }
    std::vector<Hold> updated;
    for (auto l : s.locks) {
      auto &old = l.range;
      if (old.owner() != q.owner() || !overlap(old, region)) {
        updated.push_back(l);
        continue;
      }
      if (old.start() < region.start()) {
        auto left = l;
        left.range.set_end(region.start() - 1);
        updated.push_back(left);
      }
      if (old.end() > region.end()) {
        old.set_start(region.end() + 1);
        updated.push_back(l);
      }
    }
    if (region.type() != F_UNLCK)
      updated.push_back({region, Clock::now() + lock_ttl});
    s.locks.swap(updated);
  }
  void execute(const Op &q, Reply &r) {
    switch (q.action()) {
    case Op::CREATE:
    case Op::MKDIR:
    case Op::REMOVE:
    case Op::RMDIR:
    case Op::RENAME:
      change(q, r);
      return;
    case Op::SPACE: {
      auto sp = fs::space(root);
      r.set_available(sp.available);
      r.set_capacity(sp.capacity);
      return;
    }
    default:
      break;
    }
    auto n = q.ino() ? node(q.ino()) : resolve(q.path());
    auto &state = states[n.id()];
    state.expire();
    auto time = Clock::now();
    bool save = false;
    switch (q.action()) {
    case Op::STAT:
      break;
    case Op::READ:
      require(state.owner.empty() && state.writer_waiting <= time, EAGAIN);
      state.readers = time + reader_ttl;
      break;
    case Op::BEGIN:
      require(!q.owner().empty() && S_ISREG(n.mode()), EINVAL);
      if (state.readers > time)
        state.writer_waiting = time + 75ms;
      require(state.owner.empty() && state.readers <= time, EAGAIN);
      state.writer_waiting = {};
      state.owner = q.owner();
      state.expires = time + writer_ttl;
      state.fence = random_id();
      r.set_fence(state.fence);
      break;
    case Op::COMMIT:
    case Op::CANCEL: {
      require(!state.owner.empty() && state.owner == q.owner() &&
                  state.fence == q.fence(),
              ESTALE);
      if (q.action() == Op::COMMIT) {
        auto &update = q.update();
        require(n.generation() == update.generation(), ESTALE);
        for (auto &[index, h] : update.chunks())
          require(valid(h) && index < (update.size() + block - 1) / block,
                  EINVAL);
        n.set_size(update.size());
        *n.mutable_chunks() = update.chunks();
        n.set_generation(n.generation() + 1);
        touch(n);
        save = true;
      }
      state.owner.clear();
      state.fence.clear();
      break;
    }
    case Op::LOCK:
    case Op::TEST_LOCK:
    case Op::RENEW:
      locking(state, q, r);
      return;
    case Op::CHMOD:
      n.set_mode((n.mode() & S_IFMT) | (q.mode() & 07777));
      save = true;
      break;
    case Op::CHOWN:
      if (q.uid() != UINT32_MAX)
        n.set_uid(q.uid());
      if (q.gid() != UINT32_MAX)
        n.set_gid(q.gid());
      n.set_mode(n.mode() & ~06000);
      save = true;
      break;
    case Op::TOUCH:
      if (q.mtime() != -1)
        n.set_mtime(q.mtime());
      save = true;
      break;
    default:
      throw Failure{ENOSYS};
    }
    if (save) {
      n.set_ctime(now());
      rocksdb::WriteBatch b;
      put(b, n);
      sync(b);
    }
    *r.mutable_node() = std::move(n);
  }
  Status Apply(ServerContext *c, const Op *q, Reply *r) override {
    if (!auth(c))
      return {StatusCode::PERMISSION_DENIED, "cluster key"};
    std::lock_guard lock(mutex);
    try {
      execute(*q, *r);
    } catch (const Failure &e) {
      r->set_error(e.code);
    } catch (const std::exception &e) {
      std::cerr << e.what() << std::endl;
      r->set_error(EIO);
    }
    return Status::OK;
  }

public:
  Metadata() {
    rocksdb::Options o;
    o.create_if_missing = true;
    o.paranoid_checks = true;
    rocksdb::DB *raw = nullptr;
    auto s = rocksdb::DB::Open(o, root, &raw);
    if (!s.ok())
      throw std::runtime_error(s.ToString());
    db.reset(raw);
    auto v = get("next");
    if (v.empty()) {
      Inode n;
      n.set_mode(S_IFDIR | 0755);
      n.set_id(1);
      n.set_links(2);
      n.set_uid(std::stoul(env("ROOT_UID", "0")));
      touch(n);
      rocksdb::WriteBatch b;
      put(b, n);
      b.Put("next", "2");
      sync(b);
    } else {
      next = std::stoull(v);
      std::this_thread::sleep_for(reader_ttl);
      lock_grace = Clock::now() + lock_ttl;
    }
  }
};
} // namespace nebula
int main() {
  nebula::Metadata m;
  nebula::run(m);
}
