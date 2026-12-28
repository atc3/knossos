// Standalone test for segmentation/inventorystate.h — see tests/README.md.
#include "segmentation/inventorystate.h"

#include <chrono>
#include <cstdio>
#include <string>

using namespace invstate;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static std::optional<State> parse(const std::string & text) {
    return read(text.data(), text.data() + text.size());
}

// one added row as stateJson() writes it
static std::string row(const std::uint64_t id, const int x = 10) {
    const auto n = std::to_string(id);
    return "{\"id\":\"" + n + "\",\"voxels\":\"1234\",\"sum\":[\"100\",\"-200\",\"300\"],\"rep\":[" + std::to_string(x)
           + ",20,30],\"min\":[1,2,3],\"max\":[40,50,60],\"faces\":[\"7\",\"8\",\"9\"],\"best\":512,\"measures\":3}";
}

static void writerFormat() {
    const std::string text = "{\"version\":3,\"mag\":2,\"flags\":{\"5\":1,\"6\":9},\"tags\":{\"6\":\"skelws\"},\"added\":[" + row(41) + "," + row(42, -7) + "]}";
    const auto s = parse(text);
    CHECK(s.has_value(), "the writer's own format reads");
    if (!s) {
        return;
    }
    CHECK(s->flags.size() == 2 && s->flags[0] == std::make_pair(std::uint64_t{5}, 1) && s->flags[1] == std::make_pair(std::uint64_t{6}, 9), "flags");
    CHECK(s->tags.size() == 1 && s->tags[0].first == 6 && s->tags[0].second == "skelws", "tags");
    CHECK(s->added.size() == 2, "two rows, got %zu", s->added.size());
    if (s->added.size() == 2) {
        const auto & r = s->added[0];
        CHECK(r.id == 41 && r.voxels == 1234, "id and voxels");
        CHECK(r.sum[0] == 100 && r.sum[1] == -200 && r.sum[2] == 300, "sum");
        CHECK(r.rep[0] == 10 && r.rep[1] == 20 && r.rep[2] == 30, "rep");
        CHECK(r.bboxMin[0] == 1 && r.bboxMin[2] == 3 && r.bboxMax[0] == 40 && r.bboxMax[2] == 60, "box");
        CHECK(r.faces[0] == 7 && r.faces[1] == 8 && r.faces[2] == 9, "faces");
        CHECK(r.bestCubeVoxels == 512 && r.measures == 3, "best and measures");
        CHECK(s->added[1].id == 42 && s->added[1].rep[0] == -7, "second row");
    }
    // large ids and sums, as strings, exact past 2^53
    const auto big = parse("{\"added\":[{\"id\":\"18446744073709551615\",\"voxels\":\"9007199254740993\",\"sum\":[\"-9223372036854775808\",\"9007199254740993\",\"0\"],"
                           "\"rep\":[0,0,0],\"min\":[0,0,0],\"max\":[0,0,0]}]}");
    CHECK(big && big->added.size() == 1 && big->added[0].id == 18446744073709551615ull && big->added[0].voxels == 9007199254740993ull
          && big->added[0].sum[0] == INT64_MIN && big->added[0].sum[1] == 9007199254740993ll, "64-bit values exact");
}

// what the QJsonDocument reader made of a value of the wrong type, row by row
static void oldReaderRules() {
    const auto one = [](const std::string & fields) -> std::optional<objinv::Record> {
        const auto s = parse("{\"added\":[{" + fields + "}]}");
        if (!s || s->added.empty()) {
            return std::nullopt;
        }
        return s->added.front();
    };
    const std::string boxes = "\"sum\":[\"1\",\"2\",\"3\"],\"rep\":[1,2,3],\"min\":[0,0,0],\"max\":[9,9,9]";
    CHECK(one("\"id\":\"7\"," + boxes).has_value(), "the minimum row");
    CHECK(!one("\"id\":7," + boxes), "an id as a number is skipped: toString() gave nothing");
    CHECK(!one("\"id\":\"0\"," + boxes), "id 0 is skipped");
    CHECK(!one("\"id\":\"x7\"," + boxes), "an id that is not a number is skipped");
    CHECK(!one("\"id\":\"-7\"," + boxes), "a negative id is skipped");
    CHECK(one("\"id\":\" 7 \"," + boxes) && one("\"id\":\" 7 \"," + boxes)->id == 7, "whitespace around an id, as toULongLong() allowed");
    CHECK(one("\"id\":\"+7\"," + boxes) && one("\"id\":\"+7\"," + boxes)->id == 7, "a plus sign");
    CHECK(!one("\"id\":\"18446744073709551616\"," + boxes), "an id past 64 bits is skipped");
    CHECK(!one("\"id\":\"7\",\"sum\":[\"1\",\"2\"],\"rep\":[1,2,3],\"min\":[0,0,0],\"max\":[9,9,9]"), "a sum of two is skipped");
    CHECK(!one("\"id\":\"7\",\"sum\":[\"1\",\"2\",\"3\"],\"rep\":[1,2,3,4],\"min\":[0,0,0],\"max\":[9,9,9]"), "a rep of four is skipped");
    CHECK(!one("\"id\":\"7\",\"sum\":[\"1\",\"2\",\"3\"],\"rep\":[1,2,3],\"max\":[9,9,9]"), "no min is skipped");
    CHECK(!one("\"id\":\"7\",\"sum\":\"1,2,3\",\"rep\":[1,2,3],\"min\":[0,0,0],\"max\":[9,9,9]"), "a sum that is not an array is skipped");
    if (const auto r = one("\"id\":\"7\",\"voxels\":12," + boxes)) {
        CHECK(r->voxels == 0, "voxels as a number read as 0, as toString().toULongLong() did");
    }
    if (const auto r = one("\"id\":\"7\",\"sum\":[1,\"x\",\"-3\"],\"rep\":[1.5,1e2,3000000000],\"min\":[\"4\",null,[1]],\"max\":[-2147483648,2147483647,-0]")) {
        CHECK(r->sum[0] == 0 && r->sum[1] == 0 && r->sum[2] == -3, "sum: numbers and non-numbers read as 0");
        CHECK(r->rep[0] == 0 && r->rep[1] == 100 && r->rep[2] == 0, "rep: toInt() takes whole numbers in range only (got %d %d %d)", r->rep[0], r->rep[1], r->rep[2]);
        CHECK(r->bboxMin[0] == 0 && r->bboxMin[1] == 0 && r->bboxMin[2] == 0, "min: a string, null and an array read as 0");
        CHECK(r->bboxMax[0] == INT32_MIN && r->bboxMax[1] == INT32_MAX && r->bboxMax[2] == 0, "max: the ends of the range");
    } else {
        CHECK(false, "the row of odd values reads");
    }
    if (const auto r = one("\"id\":\"7\",\"faces\":[\"1\",\"2\"]," + boxes)) {
        CHECK(r->faces[0] == 0 && r->faces[1] == 0, "faces of two read as none");
    }
    if (const auto r = one("\"id\":\"7\",\"best\":\"12\",\"measures\":7.9," + boxes)) {
        CHECK(r->bestCubeVoxels == 0 && r->measures == 7, "best as a string reads 0; measures truncates as the cast did");
    }
    if (const auto r = one("\"id\":\"7\",\"best\":-1,\"measures\":1e12," + boxes)) {
        CHECK(r->bestCubeVoxels == 0 && r->measures == 0, "out of range reads 0");
    }
    if (const auto r = one("\"id\":\"7\",\"extra\":{\"a\":[1,{\"b\":null}]},\"rep\":[9,9,9]," + boxes)) {
        CHECK(r->rep[0] == 1, "unknown members skipped, and a repeated one takes the last value");
    }
    const auto mixed = parse("{\"added\":[" + row(1) + ",7,\"s\",null,[1],{}," + row(2) + "]}");
    CHECK(mixed && mixed->added.size() == 2, "elements that are not rows are skipped");
}

static void otherMembers() {
    const auto s = parse(" \xEF\xBB\xBF{\"visited\":[\"3\",4,\"x\",\"5\"],\"flags\":{\"x\":1,\"8\":\"1\",\"9\":257,\"10\":1.0},\"tags\":"
                         "{\"20\":\"b\",\"3\":\"a\",\"x\":\"c\",\"4\":7,\"20\":\"b2\"}} ");
    CHECK(!s, "a byte order mark after a space is not one");
    const auto t = parse("\xEF\xBB\xBF{\"visited\":[\"3\",4,\"x\",\"5\"],\"flags\":{\"x\":1,\"8\":\"1\",\"9\":257,\"10\":1.0},\"tags\":"
                         "{\"20\":\"b\",\"3\":\"a\",\"x\":\"c\",\"4\":7,\"20\":\"b2\"}} \n");
    CHECK(t.has_value(), "a byte order mark and trailing whitespace");
    if (!t) {
        return;
    }
    CHECK(t->visited.size() == 2 && t->visited[0] == 3 && t->visited[1] == 5, "visited: string ids only");
    CHECK(t->flags.size() == 3, "flags: keys that are ids, got %zu", t->flags.size());
    if (t->flags.size() == 3) {
        CHECK(t->flags[0].second == 0 && t->flags[1].second == 257 && t->flags[2].second == 1, "flag values as toInt() reads them");
    }
    // in key order, as text: "20" < "3" < "4"; the repeated "20" once, its last value
    CHECK(t->tags.size() == 3, "tags, got %zu", t->tags.size());
    if (t->tags.size() == 3) {
        CHECK(t->tags[0].first == 20 && t->tags[0].second == "b2", "the repeated key's last value");
        CHECK(t->tags[1].first == 3 && t->tags[1].second == "a", "then 3");
        CHECK(t->tags[2].first == 4 && t->tags[2].second.empty(), "a tag that is not a string is empty");
    }
    const auto wrongTypes = parse("{\"flags\":[1,2],\"tags\":\"x\",\"added\":{\"id\":\"1\"},\"visited\":{}}");
    CHECK(wrongTypes && wrongTypes->flags.empty() && wrongTypes->tags.empty() && wrongTypes->added.empty() && wrongTypes->visited.empty(),
          "members of the wrong type read as empty");
}

static void strings() {
    const auto s = parse(R"({"tags":{"1":"q\" b\\ s\/ \b\f\n\r\t","2":"\u00e9\u2713\u6f22","3":"\ud83d\ude00","4":"\ud83d x","5":"\u0001","6":"raw é ✓"}})");
    CHECK(s.has_value() && s->tags.size() == 6, "escapes read");
    if (s && s->tags.size() == 6) {
        CHECK(s->tags[0].second == "q\" b\\ s/ \b\f\n\r\t", "simple escapes");
        CHECK(s->tags[1].second == "\xC3\xA9\xE2\x9C\x93\xE6\xBC\xA2", "BMP escapes to UTF-8");
        CHECK(s->tags[2].second == "\xF0\x9F\x98\x80", "a surrogate pair");
        CHECK(s->tags[3].second == "\xEF\xBF\xBD x", "a lone surrogate as U+FFFD");
        CHECK(s->tags[4].second == std::string("\x01"), "a control character");
        CHECK(s->tags[5].second == "raw \xC3\xA9 \xE2\x9C\x93", "UTF-8 as it is");
    }
}

static void notJson() {
    const char * const bad[] = {
        "", "   ", "[]", "\"x\"", "3", "null", "{", "{\"added\":[", ("{\"added\":[" "{\"id\":\"1\""), "{\"a\":1,}", "{\"a\":1} x",
        "{\"a\":01}", "{\"a\":-}", "{\"a\":.}", "{\"a\":-.}", "{\"a\":1e}", "{\"a\":+1}", "{\"a\":NaN}", "{\"a\":1e400}",
        "{\"a\":\"\\u12\"}", "{\"a\":\"unterminated}", "{a:1}", "{\"a\" 1}", "{\"a\":tru}", "{\"a\":[1 2]}",
    };
    for (const auto * text : bad) {
        CHECK(!parse(text), "not JSON, so nothing: %s", text);
    }
    std::string deep = "{\"a\":";
    for (int k = 0; k < 5000; ++k) {
        deep += '[';
    }
    CHECK(!parse(deep), "5000 levels deep fails rather than overflowing the stack");
    std::string ok = "{\"a\":";
    for (int k = 0; k < 1000; ++k) {
        ok += '[';
    }
    for (int k = 0; k < 1000; ++k) {
        ok += ']';
    }
    ok += '}';
    CHECK(parse(ok).has_value(), "1000 levels deep reads, as Qt's limit of 1024 allowed");
    CHECK(parse("{}").has_value() && parse(" { } ").has_value(), "an empty object reads, as nothing");
    // where Qt's parser was laxer than JSON, and read the file
    const auto lax = parse(R"({"tags":{"1":"\x\q"},"added":[{"id":"7","sum":["1","2","3"],"rep":[1.,.5e1,-.0],"min":[0,0,0],"max":[9,9,9]}],"z":[1.,.5,-.5]})");
    CHECK(lax && lax->tags.size() == 1 && lax->tags[0].second == "xq", "an unknown escape stands for its character");
    CHECK(lax && lax->added.size() == 1 && lax->added[0].rep[0] == 1 && lax->added[0].rep[1] == 5 && lax->added[0].rep[2] == 0,
          "numbers without digits on one side of the point");
}

static void size() {
    std::string text = "{\"version\":3,\"mag\":1,\"flags\":{},\"added\":[";
    const std::size_t n = 300000;
    for (std::size_t k = 0; k < n; ++k) {
        text += (k ? "," : "") + row(k + 1, static_cast<int>(k % 1000));
    }
    text += "]}";
    const auto t0 = std::chrono::steady_clock::now();
    const auto s = parse(text);
    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(s && s->added.size() == n && s->added.back().id == n && s->added.back().rep[0] == static_cast<int>((n - 1) % 1000), "300 000 rows");
    std::printf("300 000 rows, %.0f MB of JSON: %.0f ms\n", text.size() / 1048576.0, ms);
    CHECK(ms < 5000, "300 000 rows read in well under five seconds");
}

int main() {
    writerFormat();
    oldReaderRules();
    otherMembers();
    strings();
    notJson();
    size();
    if (failures == 0) {
        std::printf("inventorystate_test: all passed\n");
    }
    return failures == 0 ? 0 : 1;
}
