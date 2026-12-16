#include "TestDir.h"
#include "TestHelpers.h"

#include "metrics/Families.h"
#include "metrics/Histogram.h"
#include "metrics/Labels.h"
#include "metrics/MetricsFile.h"
#include "metrics/MetricsReader.h"
#include "metrics/MetricsWriter.h"
#include "metrics/PrometheusText.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <string>
#include <vector>

using namespace metrics;

namespace {
struct Env {
    metrics::testing::TestDir dir;
    MetricsFile file;
    std::vector<int32_t> stack;
    MetricsWriter w;
    std::vector<Live> live;
    std::vector<int32_t> order;
    std::vector<char> buf;
    explicit Env(int32_t n) : stack(static_cast<size_t>(n) + 1), live(static_cast<size_t>(n)), order(static_cast<size_t>(n)), buf(1 << 16) {
        const std::string p = dir.path("l.dat");
        CreateParams cp{p.c_str(), n, n, 1, 1, {}};
        EXPECT_EQ(MetricsFile::create(cp, file), FileStatus::Ok);
        w = metrics::testing::makeWriter(file, stack);
    }
    void publish(const Family& f) { ASSERT_EQ(publishFamilies(w, std::span<const Family>(&f, 1)), FamilyStatus::Ok); }
    void slot(int32_t typeId, std::string_view label, int64_t v) {
        const std::byte key[1] = {std::byte{0}};
        const AllocResult r = w.allocate(typeId, MetricKind::Counter, -1, key, label);
        ASSERT_EQ(r.status, AllocStatus::Ok);
        r.writer.add(v);
    }
    RenderResult render() {
        MetricsReader r(file);
        return PrometheusText::renderNamed(r, NamedScratch{live, order}, std::span<char>(buf));
    }
    std::string text(const RenderResult& rr) const { return std::string(buf.data(), rr.length); }
};

std::string bytes(std::initializer_list<int> b) {
    std::string s;
    for (const int c : b) s.push_back(static_cast<char>(c));
    return s;
}
std::string pair(const std::string& value) { return "a=\"" + value + "\""; }
}  // namespace

TEST(Labels, ValidNamesRegression) {
    for (const char* n : {"a", "_a", "a1", "A_b9", "_", "_x_", "le", "Z"}) EXPECT_TRUE(isValidLabelName(n)) << n;
}

TEST(Labels, InvalidNamesRegression) {
    for (const char* n : {"", "1a", "a-b", "a b", "a:b", "a.b", "__x", "__", "a\"b", "a,b", "a=b", "\xC3\xA9"}) {
        EXPECT_FALSE(isValidLabelName(n)) << n;
    }
}

TEST(Labels, ValidSetsRegression) {
    for (const char* s : {"", "a=\"b\"", "a=\"b\",c=\"d\"", "a=\"\"", "a=\"b c\"", "a=\"{}\"", "a=\"x=y,z=\\\"w\\\"\"",
                          "a=\"\\\\\"", "a=\"\\\"\"", "a=\"\\n\"", "a=\"1\",_b=\"2\",c3=\"3\"", "rule=\"1\""}) {
        EXPECT_TRUE(isValidLabelSet(s, false)) << s;
        EXPECT_TRUE(isValidLabelSet(s, true)) << s;
    }
}

TEST(Labels, InvalidSetsRegression) {
    for (const char* s : {"a=b", "a=\"b\" ,c=\"d\"", "a=\"b\", c=\"d\"", "a=\"b\",", ",a=\"b\"", "a=\"b\",,c=\"d\"",
                          "a=\"b\"c=\"d\"", "a=\"b", "a=\"b\\\"", "a=\"b\"c\"", "a=\"\\q\"", "a=\"\\\"", "a=\"x\ny\"",
                          "=\"x\"", "a", "a=", "a=\"", "1a=\"x\"", "__a=\"x\"", "a=\"1\",a=\"2\"", "a=\"1\",b=\"2\",a=\"3\"",
                          " a=\"b\"", "a =\"b\"", "a=\"b\"}", "{a=\"b\"}"}) {
        EXPECT_FALSE(isValidLabelSet(s, false)) << s;
    }
}

TEST(Labels, PairLimitRegression) {
    const auto set = [](size_t n) {
        std::string s;
        for (size_t i = 0; i < n; ++i) s += (i ? ",l" : "l") + std::to_string(i) + "=\"v\"";
        return s;
    };
    EXPECT_TRUE(isValidLabelSet(set(kMaxLabelPairs), false));
    EXPECT_FALSE(isValidLabelSet(set(kMaxLabelPairs + 1), false));
}

TEST(Labels, ReservedLeRegression) {
    EXPECT_TRUE(isValidLabelSet("le=\"1\"", false));
    EXPECT_FALSE(isValidLabelSet("le=\"1\"", true));
    EXPECT_FALSE(isValidLabelSet("a=\"1\",le=\"1\"", true));
    EXPECT_TRUE(isValidLabelSet("rule=\"1\",le2=\"1\"", true));
}

TEST(Labels, Utf8ValidRegression) {
    const std::vector<std::string> ok = {
        "plain", bytes({0xC3, 0xA9}), bytes({0xE2, 0x82, 0xAC}), bytes({0xF0, 0x9F, 0x98, 0x80}),
        bytes({0xC2, 0x80}), bytes({0xDF, 0xBF}), bytes({0xE0, 0xA0, 0x80}), bytes({0xED, 0x9F, 0xBF}),
        bytes({0xEE, 0x80, 0x80}), bytes({0xEF, 0xBF, 0xBF}), bytes({0xF0, 0x90, 0x80, 0x80}),
        bytes({0xF4, 0x8F, 0xBF, 0xBF}), bytes({0x00, 0x7F})};
    for (const std::string& v : ok) EXPECT_TRUE(isValidLabelSet(pair(v), false)) << pair(v);
}

TEST(Labels, Utf8InvalidRegression) {
    const std::vector<std::string> bad = {
        bytes({0xC0, 0x80}),              // overlong NUL
        bytes({0xC1, 0xBF}),              // overlong
        bytes({0xE0, 0x80, 0x80}),        // overlong
        bytes({0xE0, 0x9F, 0xBF}),        // overlong
        bytes({0xF0, 0x80, 0x80, 0x80}),  // overlong
        bytes({0xF0, 0x8F, 0xBF, 0xBF}),  // overlong
        bytes({0xED, 0xA0, 0x80}),        // U+D800
        bytes({0xED, 0xBF, 0xBF}),        // U+DFFF
        bytes({0xF4, 0x90, 0x80, 0x80}),  // U+110000
        bytes({0xF5, 0x80, 0x80, 0x80}),
        bytes({0xFF}),
        bytes({0x80}),                    // lone continuation
        bytes({0xC3}),                    // truncated: the closing quote follows
        bytes({0xE2, 0x82}),
        bytes({0xF0, 0x9F, 0x98}),
        bytes({0xC3, 0x28}),              // bad continuation
        bytes({0xE2, 0x28, 0xA1}),
        bytes({0xF0, 0x28, 0x8C, 0xBC})};
    for (const std::string& v : bad) EXPECT_FALSE(isValidLabelSet(pair(v), false)) << pair(v);
}

TEST(Labels, SetAddEscapesRegression) {
    LabelSet s;
    EXPECT_EQ(s.view(), "");
    EXPECT_EQ(s.size(), 0u);
    EXPECT_TRUE(s.add("a", "x"));
    EXPECT_EQ(s.view(), "a=\"x\"");
    EXPECT_TRUE(s.add("b", "q\"q"));
    EXPECT_TRUE(s.add("c", "back\\slash"));
    EXPECT_TRUE(s.add("d", "two\nlines"));
    EXPECT_TRUE(s.add("e", ""));
    EXPECT_EQ(s.view(), "a=\"x\",b=\"q\\\"q\",c=\"back\\\\slash\",d=\"two\\nlines\",e=\"\"");
    EXPECT_EQ(s.size(), s.view().size());
    EXPECT_TRUE(isValidLabelSet(s.view(), false));
}

TEST(Labels, SetAddRefusalsLeaveSetUnchangedRegression) {
    LabelSet s;
    ASSERT_TRUE(s.add("a", "1"));
    const std::string before(s.view());
    EXPECT_FALSE(s.add("1x", "v"));
    EXPECT_FALSE(s.add("", "v"));
    EXPECT_FALSE(s.add("__x", "v"));
    EXPECT_FALSE(s.add("a", "2"));  // already present
    EXPECT_EQ(s.view(), before);
    // A name that is a prefix of, or contained in, a value or another name is not a duplicate.
    EXPECT_TRUE(s.add("b", "a"));
    EXPECT_TRUE(s.add("ab", "x"));
    EXPECT_FALSE(s.add("b", "z"));
    EXPECT_FALSE(s.add("ab", "z"));
    EXPECT_TRUE(isValidLabelSet(s.view(), false));
}

TEST(Labels, SetAddCapacityRegression) {
    LabelSet s;
    // a="<v>" is 4 + |v| bytes: an exact fit is accepted, one byte more is not.
    ASSERT_TRUE(s.add("a", std::string(kMaxLabelLength - 4, 'v')));
    EXPECT_EQ(s.size(), static_cast<size_t>(kMaxLabelLength));
    const std::string full(s.view());
    EXPECT_FALSE(s.add("b", ""));
    EXPECT_EQ(s.view(), full);
    LabelSet t;
    EXPECT_FALSE(t.add("a", std::string(kMaxLabelLength - 3, 'v')));
    EXPECT_EQ(t.size(), 0u);
    // Escaping counts: 182 quotes escape to 364 bytes and leave no room for a="".
    LabelSet u;
    EXPECT_FALSE(u.add("a", std::string(static_cast<size_t>(kMaxLabelLength) / 2, '"')));
    EXPECT_TRUE(u.add("a", std::string(static_cast<size_t>(kMaxLabelLength - 4) / 2, '"')));
    EXPECT_EQ(u.size(), static_cast<size_t>(kMaxLabelLength));
    EXPECT_TRUE(isValidLabelSet(u.view(), false));
}

TEST(Labels, SetPairLimitRegression) {
    LabelSet s;
    for (size_t i = 0; i < kMaxLabelPairs; ++i) ASSERT_TRUE(s.add("l" + std::to_string(i), "v")) << i;
    const std::string before(s.view());
    EXPECT_FALSE(s.add("extra", "v"));
    EXPECT_EQ(s.view(), before);
    EXPECT_TRUE(isValidLabelSet(s.view(), false));
}

TEST(Labels, SetRoundTripsThroughValidatorRegression) {
    const std::vector<std::string> values = {"", "plain", "a\"b", "c\\", "\\\"", "\n", "x\ny\"z\\", "{}", "a=b,c=d",
                                             bytes({0xC3, 0xA9}), bytes({0xF0, 0x9F, 0x98, 0x80, '"'}), "\\n"};
    for (const std::string& v : values) {
        LabelSet s;
        ASSERT_TRUE(s.add("k", v));
        ASSERT_TRUE(s.add("z", v));
        EXPECT_TRUE(isValidLabelSet(s.view(), false)) << s.view();
        EXPECT_TRUE(isValidLabelSet(s.view(), true)) << s.view();
    }
    // add does not check UTF-8; the validator does.
    LabelSet bad;
    EXPECT_TRUE(bad.add("k", bytes({0xC3})));
    EXPECT_FALSE(isValidLabelSet(bad.view(), false));
}

TEST(Labels, UnescapedQuoteAndBackslashSkippedByRendererRegression) {
    Env env(16);
    env.publish({7, "rune_ns_produce_bytes_total", "P.", FamilyType::Counter});
    // Namespace names a"b and c\ spliced in without escaping, a bad name and a duplicate name.
    env.slot(7, std::string("ns=\"") + "a\"b" + "\",ns_id=\"1\"", 1);
    env.slot(7, std::string("ns=\"") + "c\\" + "\",ns_id=\"2\"", 1);
    env.slot(7, "1ns=\"x\"", 1);
    env.slot(7, "ns=\"x\",ns=\"y\"", 1);
    env.slot(7, "ns=\"ok\",ns_id=\"3\"", 4);
    const RenderResult rr = env.render();
    EXPECT_FALSE(rr.overflow);
    EXPECT_EQ(rr.skipped, 4u);
    EXPECT_EQ(env.text(rr),
              "# HELP rune_ns_produce_bytes_total P.\n# TYPE rune_ns_produce_bytes_total counter\n"
              "rune_ns_produce_bytes_total{ns=\"ok\",ns_id=\"3\"} 4\n");
}

TEST(Labels, SetBuiltLabelsPrintedByRendererRegression) {
    Env env(16);
    env.publish({7, "rune_ns_produce_bytes_total", "P.", FamilyType::Counter});
    env.publish({8, "herald_tenant_requests_total", "R.", FamilyType::Counter});
    LabelSet a;
    ASSERT_TRUE(a.add("ns", "a\"b"));
    ASSERT_TRUE(a.add("ns_id", "1"));
    LabelSet c;
    ASSERT_TRUE(c.add("ns", "c\\"));
    ASSERT_TRUE(c.add("ns_id", "2"));
    LabelSet t;
    ASSERT_TRUE(t.add("tenant", "acme{eu}"));
    env.slot(7, a.view(), 1);
    env.slot(7, c.view(), 2);
    env.slot(8, t.view(), 5);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 0u);
    EXPECT_EQ(env.text(rr),
              "# HELP rune_ns_produce_bytes_total P.\n# TYPE rune_ns_produce_bytes_total counter\n"
              "rune_ns_produce_bytes_total{ns=\"a\\\"b\",ns_id=\"1\"} 1\n"
              "rune_ns_produce_bytes_total{ns=\"c\\\\\",ns_id=\"2\"} 2\n"
              "# HELP herald_tenant_requests_total R.\n# TYPE herald_tenant_requests_total counter\n"
              "herald_tenant_requests_total{tenant=\"acme{eu}\"} 5\n");
}

TEST(Labels, BadUtf8SkippedByRendererRegression) {
    Env env(8);
    env.publish({7, "a_total", "A.", FamilyType::Counter});
    env.slot(7, pair(bytes({0xC0, 0x80})), 1);
    env.slot(7, pair("caf" + bytes({0xC3, 0xA9})), 2);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 1u);
    EXPECT_EQ(env.text(rr), "# HELP a_total A.\n# TYPE a_total counter\na_total{a=\"caf" + bytes({0xC3, 0xA9}) + "\"} 2\n");
}

TEST(Labels, HistogramBaseWithLeSkippedByRendererRegression) {
    Env env(8);
    env.publish({5, "h", "H.", FamilyType::Histogram, Merge::Sum, LabelMode::Set, 505, 0});
    // Hand-built: the base already holds an le, so the bucket label has two.
    env.slot(5, "le=\"9\",le=\"+Inf\"", 1);
    env.slot(505, "le=\"9\"", 1);
    const RenderResult rr = env.render();
    EXPECT_EQ(rr.skipped, 1u);
    EXPECT_EQ(env.text(rr), "# HELP h H.\n# TYPE h histogram\n");
}

TEST(Labels, AllocateHistogramRefusesBadBaseRegression) {
    Env env(32);
    const int64_t bounds[] = {1, 2};
    HistogramWriter h;
    for (const char* base : {"a=\"b\"c", "le=\"1\"", "a=\"1\",le=\"2\"", "a=\"1\",a=\"2\"", "a=b", "a=\"x\ny\"", "1a=\"x\"",
                             "a=\"b\","}) {
        EXPECT_EQ(allocateHistogram(env.w, 5, 6, base, bounds, 0, h), HistogramStatus::BadLabel) << base;
        EXPECT_FALSE(h.bound());
        EXPECT_EQ(env.w.allocatedCount(), 0) << base;
    }
    LabelSet ok;
    ASSERT_TRUE(ok.add("lane", "a\"b"));
    EXPECT_EQ(allocateHistogram(env.w, 5, 6, ok.view(), bounds, 0, h), HistogramStatus::Ok);
    EXPECT_EQ(allocateHistogram(env.w, 5, 6, "", bounds, 0, h), HistogramStatus::Ok);
}
