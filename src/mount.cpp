#define FUSE_USE_VERSION 35
#include "client.hpp"
#include <fuse3/fuse.h>
#include <httplib.h>
#include <sys/statvfs.h>
namespace nebula {
struct Handle {
  Id id;
  std::shared_ptr<File> file;
};
static Client *client;
static Handle &handle(fuse_file_info *info) {
  return *reinterpret_cast<Handle *>(info->fh);
}
static Op target(Op::Action a, const char *path, fuse_file_info *info) {
  return info && info->fh ? Client::by_id(a, handle(info).id)
                          : Client::at(a, path);
}
template <class F> int wrap(F fn) {
  try {
    return fn();
  } catch (const Failure &e) {
    return -e.code;
  } catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return -EIO;
  }
}
static timespec stamp(int64_t ns) { return {ns / 1000000000, ns % 1000000000}; }
static void attrs(const Inode &n, struct stat *s) {
  *s = {};
  s->st_ino = n.id();
  s->st_uid = n.uid();
  s->st_gid = n.gid();
  s->st_mode = n.mode();
  s->st_size = n.size();
  s->st_nlink = n.links();
  s->st_blksize = block;
  s->st_blocks = (n.size() + 511) / 512;
  s->st_mtim = stamp(n.mtime());
  s->st_ctim = stamp(n.ctime());
  s->st_atim = s->st_mtim;
}
static int attach(Inode n, fuse_file_info *fi) {
  require(S_ISREG(n.mode()), EISDIR);
  auto f = client->file(n);
  if (fi->flags & O_TRUNC)
    client->resize(*f, 0);
  fi->fh = reinterpret_cast<uint64_t>(new Handle{n.id(), f});
  fi->direct_io = 1;
  return 0;
}
static Op creation(Op::Action a, const char *p, mode_t mode) {
  auto q = Client::at(a, p);
  auto ctx = fuse_get_context();
  q.set_uid(ctx->uid);
  q.set_gid(ctx->gid);
  q.set_mode(mode);
  return q;
}
static int flush(const char *, fuse_file_info *fi) {
  return wrap([&] {
    client->flush(*handle(fi).file);
    return 0;
  });
}
static fuse_operations ops() {
  fuse_operations o{};
  o.init = [](fuse_conn_info *, fuse_config *c) -> void * {
    c->entry_timeout = 0;
    c->negative_timeout = 0;
    c->attr_timeout = 0;
    c->use_ino = 1;
    c->hard_remove = 1;
    c->nullpath_ok = 1;
    return nullptr;
  };
  o.getattr = [](const char *p, struct stat *s, fuse_file_info *fi) {
    return wrap([&] {
      auto n = client->send(target(Op::STAT, p, fi)).node();
      if (S_ISREG(n.mode())) {
        auto f = client->file(n);
        std::lock_guard lock(f->mutex);
        if (!f->fence.empty()) {
          n.set_size(f->node.size());
          n.set_mtime(f->node.mtime());
        }
      }
      attrs(n, s);
      return 0;
    });
  };
  o.opendir = [](const char *p, fuse_file_info *fi) {
    return wrap([&] {
      auto n = client->send(Client::at(Op::STAT, p)).node();
      require(S_ISDIR(n.mode()), ENOTDIR);
      // Keep an independent snapshot per open directory so offsets survive
      // renames and concurrent changes between getdents calls.
      auto f = std::make_shared<File>();
      f->node = std::move(n);
      fi->fh = reinterpret_cast<uint64_t>(new Handle{f->node.id(), f});
      return 0;
    });
  };
  o.releasedir = [](const char *, fuse_file_info *fi) {
    delete &handle(fi);
    return 0;
  };
  o.readdir = [](const char *, void *buf, fuse_fill_dir_t fill, off_t off,
                 fuse_file_info *fi, fuse_readdir_flags) {
    return wrap([&] {
      const auto &n = handle(fi).file->node;
      std::vector<std::string> names{".", ".."};
      for (auto &[name, _] : n.children())
        names.push_back(name);
      std::sort(names.begin() + 2, names.end());
      for (size_t i = off; i < names.size(); i++)
        if (fill(buf, names[i].c_str(), nullptr, i + 1,
                 static_cast<fuse_fill_dir_flags>(0)))
          break;
      return 0;
    });
  };
  o.mkdir = [](const char *p, mode_t mode) {
    return wrap([&] {
      client->send(creation(Op::MKDIR, p, mode));
      return 0;
    });
  };
  o.create = [](const char *p, mode_t mode, fuse_file_info *fi) {
    return wrap([&] {
      return attach(client->send(creation(Op::CREATE, p, mode)).node(), fi);
    });
  };
  o.open = [](const char *p, fuse_file_info *fi) {
    return wrap([&] {
      return attach(client->send(Client::at(Op::STAT, p)).node(), fi);
    });
  };
  o.unlink = [](const char *p) {
    return wrap([&] {
      client->send(Client::at(Op::REMOVE, p));
      return 0;
    });
  };
  o.rmdir = [](const char *p) {
    return wrap([&] {
      client->send(Client::at(Op::RMDIR, p));
      return 0;
    });
  };
  o.rename = [](const char *a, const char *b, unsigned flags) {
    return wrap([&] {
      auto q = Client::at(Op::RENAME, a);
      q.set_dest(b);
      q.set_flags(flags);
      client->send(q);
      return 0;
    });
  };
  o.chmod = [](const char *p, mode_t mode, fuse_file_info *fi) {
    return wrap([&] {
      auto q = target(Op::CHMOD, p, fi);
      q.set_mode(mode);
      client->send(q);
      return 0;
    });
  };
  o.chown = [](const char *p, uid_t u, gid_t g, fuse_file_info *fi) {
    return wrap([&] {
      auto q = target(Op::CHOWN, p, fi);
      q.set_uid(u);
      q.set_gid(g);
      client->send(q);
      return 0;
    });
  };
  o.utimens = [](const char *p, const timespec t[2], fuse_file_info *fi) {
    return wrap([&] {
      auto q = target(Op::TOUCH, p, fi);
      q.set_mtime(!t || t[1].tv_nsec == UTIME_NOW ? now()
                  : t[1].tv_nsec == UTIME_OMIT
                      ? -1
                      : t[1].tv_sec * 1000000000LL + t[1].tv_nsec);
      client->send(q);
      return 0;
    });
  };
  o.truncate = [](const char *p, off_t size, fuse_file_info *fi) {
    return wrap([&] {
      require(size >= 0, EINVAL);
      auto f = fi && fi->fh
                   ? handle(fi).file
                   : client->file(client->send(Client::at(Op::STAT, p)).node());
      client->resize(*f, size);
      return 0;
    });
  };
  o.read = [](const char *, char *data, size_t size, off_t off,
              fuse_file_info *fi) {
    return wrap(
        [&] { return client->read(*handle(fi).file, data, size, off); });
  };
  o.write = [](const char *, const char *data, size_t size, off_t off,
               fuse_file_info *fi) {
    return wrap([&] {
      return client->write(*handle(fi).file, data, size, off,
                           fi->flags & O_APPEND,
                           fi->flags & (O_SYNC | O_DSYNC));
    });
  };
  o.flush = flush;
  o.fsync = [](const char *p, int, fuse_file_info *fi) { return flush(p, fi); };
  o.fsyncdir = [](const char *, int, fuse_file_info *) { return 0; };
  o.release = [](const char *p, fuse_file_info *fi) {
    int rc = flush(p, fi);
    std::unique_ptr<Handle> h(&handle(fi));
    if (fi->flock_release) {
      LockRange l;
      l.set_flock(true);
      l.set_type(F_UNLCK);
      l.set_end(UINT64_MAX);
      wrap([&] {
        client->locking(h->id, fi->lock_owner, l, false, false);
        return 0;
      });
    }
    return rc;
  };
  o.flock = [](const char *, fuse_file_info *fi, int flags) {
    return wrap([&] {
      auto &h = handle(fi);
      LockRange l;
      l.set_flock(true);
      l.set_end(UINT64_MAX);
      l.set_type(flags & LOCK_UN   ? F_UNLCK
                 : flags & LOCK_EX ? F_WRLCK
                                   : F_RDLCK);
      if (l.type() == F_UNLCK)
        client->flush(*h.file);
      client->locking(h.id, fi->lock_owner, l, false, !(flags & LOCK_NB));
      return 0;
    });
  };
  o.lock = [](const char *, fuse_file_info *fi, int cmd, struct flock *fl) {
    return wrap([&] {
      auto &h = handle(fi);
      LockRange l;
      l.set_type(fl->l_type);
      l.set_pid(fl->l_pid);
      l.set_start(fl->l_start);
      l.set_end(fl->l_len ? uint64_t(fl->l_start) + fl->l_len - 1 : UINT64_MAX);
      if (l.type() == F_UNLCK)
        client->flush(*h.file);
      auto result = client->locking(h.id, fi->lock_owner, l, cmd == F_GETLK,
                                    cmd == F_SETLKW);
      if (cmd == F_GETLK) {
        fl->l_type = result.type();
        fl->l_pid = result.pid();
        fl->l_start = result.start();
        fl->l_len =
            result.end() == UINT64_MAX ? 0 : result.end() - result.start() + 1;
      }
      return 0;
    });
  };
  o.statfs = [](const char *, struct statvfs *v) {
    return wrap([&] {
      auto r = client->send(Client::at(Op::SPACE, "/"));
      *v = {};
      v->f_bsize = v->f_frsize = 4096;
      v->f_blocks = r.capacity() / 4096;
      v->f_bfree = v->f_bavail = r.available() / 4096;
      v->f_namemax = 255;
      return 0;
    });
  };
  return o;
}
} // namespace nebula
int main(int argc, char **argv) {
  using namespace nebula;
  try {
    token();
    Client c;
    client = &c;
    auto check = c.send(Client::at(Op::STAT, "/"));
    (void)check;
    httplib::Server http;
    std::thread server;
    http.Get("/metrics", [](const httplib::Request &, httplib::Response &r) {
      r.set_content(metrics.text(), "text/plain; version=0.0.4");
    });
    int port = std::stoi(env("METRICS_PORT", "0"));
    if (port) {
      if (!http.bind_to_port("127.0.0.1", port))
        return 2;
      server = std::thread([&] { http.listen_after_bind(); });
    }
    auto operations = ops();
    std::vector<char *> args(argv, argv + argc);
    args.push_back(const_cast<char *>("-f"));
    args.push_back(const_cast<char *>(
        "-odefault_permissions,fsname=nebula,subtype=nebulafs,max_threads=16"));
    int result = fuse_main(int(args.size()), args.data(), &operations, nullptr);
    if (port) {
      http.stop();
      server.join();
    }
    return result;
  } catch (const Failure &e) {
    std::cerr << strerror(e.code) << std::endl;
    return 1;
  }
}
