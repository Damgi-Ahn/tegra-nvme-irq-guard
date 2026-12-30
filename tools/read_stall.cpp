// SPDX-License-Identifier: GPL-2.0
// read_stall <directory> <seconds> [workers] - O_DIRECT 1 MiB random reads, one
// worker per CPU, and how long the slowest ones took.
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
  using Clock = std::chrono::steady_clock;
  constexpr long kFile = 256L << 20;
  constexpr long kRead = 1L << 20;
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <directory> <seconds> [workers]\n", argv[0]);
    return 2;
  }
  const std::string dir = argv[1];
  const int seconds = std::atoi(argv[2]);
  const int cpus = static_cast<int>(std::thread::hardware_concurrency());
  const int workers = argc > 3 ? std::atoi(argv[3]) : std::min(cpus, 8);

  for (int i = 0; i < workers; ++i) {
    const std::string path = dir + "/read_stall." + std::to_string(i);
    const int fd = open(path.c_str(), O_RDWR | O_CREAT, 0644);
    if (fd < 0) return 1;
    if (lseek(fd, 0, SEEK_END) < kFile) {
      const std::vector<char> block(kRead, static_cast<char>(i + 1));
      lseek(fd, 0, SEEK_SET);
      for (long n = 0; n < kFile; n += kRead) {
        if (write(fd, block.data(), block.size()) != kRead) return 1;
      }
      fsync(fd);
    }
    close(fd);
  }

  std::atomic<bool> stop{false};
  std::atomic<bool> failed{false};
  std::atomic<long> reads{0};
  std::mutex lock;
  double slowest = 0;
  long slow = 0;
  std::vector<std::thread> threads;
  for (int i = 0; i < workers; ++i) {
    threads.emplace_back([&, i] {
      cpu_set_t set;
      CPU_ZERO(&set);
      CPU_SET(i % cpus, &set);
      sched_setaffinity(0, sizeof set, &set);
      const std::string path = dir + "/read_stall." + std::to_string(i);
      const int fd = open(path.c_str(), O_RDONLY | O_DIRECT);
      void* buffer = nullptr;
      if (fd < 0 || posix_memalign(&buffer, 4096, kRead) != 0) {
        failed = true;
        return;
      }
      std::mt19937 random(static_cast<unsigned>(i));
      while (!stop) {
        const long at = static_cast<long>(random() % (kFile / kRead)) * kRead;
        const auto begin = Clock::now();
        if (pread(fd, buffer, kRead, at) != kRead) {
          failed = true;
          break;
        }
        const double s = std::chrono::duration<double>(Clock::now() - begin).count();
        ++reads;
        const std::lock_guard<std::mutex> hold(lock);
        slowest = std::max(slowest, s);
        if (s > 0.5) ++slow;
      }
      free(buffer);
      close(fd);
    });
  }
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  stop = true;
  for (auto& t : threads) t.join();
  std::printf("reads %ld, slowest %.4f s, longer than 0.5 s: %ld\n", reads.load(), slowest, slow);
  return failed ? 1 : 0;
}
