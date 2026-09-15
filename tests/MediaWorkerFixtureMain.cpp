#include <cstdio>
#include <thread>

#ifdef MEDIA_WORKER_FIXTURE_HANG
#include <chrono>
#endif

int main()
{
#ifdef MEDIA_WORKER_FIXTURE_HANG
  std::this_thread::sleep_for(std::chrono::hours(1));
#else
  constexpr char invalidFrame[] = "not-a-media-worker-frame";
  static_cast<void>(std::fwrite(invalidFrame, 1, sizeof(invalidFrame) - 1, stdout));
  static_cast<void>(std::fflush(stdout));
#endif
  return 0;
}
