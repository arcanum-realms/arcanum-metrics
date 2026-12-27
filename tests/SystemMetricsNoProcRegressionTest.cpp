// Built with METRICS_HAS_PROC=0: what a platform without /proc gets.
#include "TestDir.h"
#include "TestHelpers.h"

#include "metrics/MetricsFile.h"
#include "metrics/MetricsWriter.h"
#include "metrics/SystemMetrics.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace metrics;

static_assert(METRICS_HAS_PROC == 0);

TEST(SystemMetricsNoProcRegression, InitWithoutProcIsRefusedRegression) {
    metrics::testing::TestDir dir;
    const std::string p = dir.path("s.dat");
    MetricsFile file;
    CreateParams cp{p.c_str(), 64, 64, 1, 1, {}};
    ASSERT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
    std::vector<int32_t> stack(64);
    MetricsWriter writer = metrics::testing::makeWriter(file, stack);
    SystemMetrics system;
    EXPECT_EQ(system.init(writer, {1'000'000'000, "/proc/self"}, {}), SystemMetrics::Status::OpenFailed);
    EXPECT_EQ(system.doWork(2'000'000'000), 0);
    EXPECT_EQ(writer.allocatedCount(), 0);
}
