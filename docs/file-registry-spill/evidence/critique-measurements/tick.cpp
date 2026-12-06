// CPU cost of per-instance 100 ms timers on one TDLib scheduler thread: N actors, each re-arms set_timeout_in(0.1).
#include "td/actor/actor.h"
#include "td/actor/ConcurrentScheduler.h"
#include "td/utils/Time.h"
#include "td/utils/Random.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <sys/resource.h>
#include <time.h>
static std::atomic<long> ticks{0};
class Ticker final : public td::Actor {
  double period_;
 public:
  explicit Ticker(double p) : period_(p) {}
  void start_up() final { set_timeout_in(period_ * (td::Random::fast(0, 1000) / 1000.0)); }
  void timeout_expired() final { ticks++; set_timeout_in(period_); }
};
class Stopper final : public td::Actor {
 public:
  void start_up() final { set_timeout_in(10.0); }
  void timeout_expired() final { td::Scheduler::instance()->finish(); stop(); }
};
static double thread_cpu() { timespec t; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
int main(int argc, char **argv) {
  int n = atoi(argv[1]); double period = argc > 2 ? atof(argv[2]) : 0.1;
  td::ConcurrentScheduler sched(0, 0);
  {
    auto guard = sched.get_main_guard();
    for (int i = 0; i < n; i++) td::create_actor<Ticker>("T", period).release();
    td::create_actor<Stopper>("S").release();
  }
  sched.start();
  double c0 = thread_cpu(), w0 = td::Time::now();
  while (sched.run_main(10)) {}
  double c1 = thread_cpu(), w1 = td::Time::now();
  sched.finish();
  printf("actors %d period %.2fs: %ld ticks in %.1fs, main-thread CPU %.4fs = %.2f%% of a core, %.2f us/tick\n", n, period, ticks.load(),
         w1 - w0, c1 - c0, 100 * (c1 - c0) / (w1 - w0), ticks.load() ? 1e6 * (c1 - c0) / ticks.load() : 0.0);
}
