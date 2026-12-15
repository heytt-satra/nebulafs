#pragma once
#include "nebula.grpc.pb.h"
#include <algorithm>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <grpcpp/grpcpp.h>
#include <iostream>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
namespace nebula {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using grpc::ClientContext;
using grpc::ServerContext;
using grpc::Status;
using grpc::StatusCode;
namespace fs = std::filesystem;
constexpr size_t block = 1 << 20;
constexpr auto reader_ttl = 40ms;
constexpr auto writer_ttl = 8s;
constexpr auto lock_ttl = 12s;
constexpr int frame = 32 << 20;
inline int64_t now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
inline std::string env(const char *key, std::string fallback = "") {
  auto s = getenv(key);
  return s ? s : fallback;
}
inline const std::string &token() {
  static std::string key = env("NEBULA_KEY");
  if (key.size() < 24)
    throw std::runtime_error("NEBULA_KEY must have at least 24 characters");
  return key;
}
inline std::string hex(const unsigned char *bytes, size_t n) {
  constexpr char chars[] = "0123456789abcdef";
  std::string result;
  result.reserve(2 * n);
  for (size_t i = 0; i < n; i++) {
    result += chars[bytes[i] >> 4];
    result += chars[bytes[i] & 15];
  }
  return result;
}
inline std::string sha(std::string_view bytes) {
  unsigned char h[32];
  if (!SHA256(reinterpret_cast<const unsigned char *>(bytes.data()),
              bytes.size(), h))
    throw std::runtime_error("SHA256");
  return hex(h, sizeof h);
}
inline bool valid(const std::string &h) {
  return h.size() == 64 &&
         h.find_first_not_of("0123456789abcdef") == std::string::npos;
}
inline std::string random_id() {
  unsigned char bytes[16];
  if (RAND_bytes(bytes, 16) != 1)
    throw std::runtime_error("random");
  return hex(bytes, 16);
}
inline bool auth(ServerContext *ctx) {
  auto &m = ctx->client_metadata();
  auto it = m.find("x-nebula-key");
  return it != m.end() &&
         std::string_view(it->second.data(), it->second.size()) == token();
}
inline void prepare(ClientContext &ctx, int ms = 2500) {
  ctx.AddMetadata("x-nebula-key", token());
  ctx.set_deadline(std::chrono::system_clock::now() +
                   std::chrono::milliseconds(ms));
}
inline auto channel(const std::string &endpoint) {
  grpc::ChannelArguments args;
  args.SetMaxReceiveMessageSize(frame);
  args.SetMaxSendMessageSize(frame);
  args.SetInt(GRPC_ARG_INITIAL_RECONNECT_BACKOFF_MS, 100);
  args.SetInt(GRPC_ARG_MAX_RECONNECT_BACKOFF_MS, 500);
  return grpc::CreateCustomChannel(endpoint, grpc::InsecureChannelCredentials(),
                                   args);
}
inline void run(grpc::Service &svc) {
  token();
  grpc::ServerBuilder b;
  b.SetMaxReceiveMessageSize(frame);
  b.SetMaxSendMessageSize(frame);
  b.AddListeningPort(env("LISTEN", "127.0.0.1:7700"),
                     grpc::InsecureServerCredentials());
  b.RegisterService(&svc);
  auto server = b.BuildAndStart();
  if (!server)
    throw std::runtime_error("listen failed");
  server->Wait();
}
struct Failure {
  int code;
};
inline void require(bool ok, int err) {
  if (!ok)
    throw Failure{err};
}
inline void durable(const fs::path &path, std::string_view bytes) {
  auto tmp = path.string() + "." + random_id() + ".tmp";
  int fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  require(fd >= 0, errno);
  try {
    while (!bytes.empty()) {
      auto n = write(fd, bytes.data(), bytes.size());
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw Failure{n < 0 ? errno : EIO};
      bytes.remove_prefix(n);
    }
    if (fdatasync(fd))
      throw Failure{errno};
    close(fd);
    fd = -1;
    if (rename(tmp.c_str(), path.c_str()))
      throw Failure{errno};
    int dir = open(path.parent_path().c_str(), O_DIRECTORY | O_RDONLY);
    if (dir < 0)
      throw Failure{errno};
    int rc = fsync(dir);
    close(dir);
    require(rc == 0, EIO);
  } catch (...) {
    if (fd >= 0)
      close(fd);
    unlink(tmp.c_str());
    throw;
  }
}
inline std::string load_file(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  require(in.good(), ENOENT);
  in.seekg(0, std::ios::end);
  auto length = in.tellg();
  require(length >= 0 && length <= std::streamoff(2 * block), EIO);
  std::string data(static_cast<size_t>(length), 0);
  in.seekg(0);
  require(bool(in.read(data.data(), length)), EIO);
  return data;
}
} // namespace nebula
