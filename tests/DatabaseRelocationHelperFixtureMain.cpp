#include <QtCore/QtEnvironmentVariables>
#include <atomic>
#include <chrono>
#include <thread>

int main()
{
  if (qEnvironmentVariableIsSet("FSDC_FIXTURE_USE_CPU"))
  {
    std::atomic_uint counter = 0;
    for (;;) ++counter;
  }
  std::this_thread::sleep_for(std::chrono::hours(1));
  return 0;
}
