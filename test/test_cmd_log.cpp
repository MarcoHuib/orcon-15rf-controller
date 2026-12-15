// Host test of src/cmd_log.h: the bounded command log of beta 3's diagnostics.
#include "cmd_log.h"
#include <stdio.h>
#include <string.h>
static int fails = 0, checks = 0;
#define CHECK(c, m) do { ++checks; if (!(c)) { ++fails; printf("FAIL %s\n", m); } } while (0)
int main() {
    static char buf[4096];
    cmdlog::Log l;
    l.add(1000, cmdlog::HOMEKIT, "2", 202, "");
    CHECK(l.pending(), "an accepted command waits for its outcome");
    l.add(1100, cmdlog::MATTER, "2", 409, "unit-already-in-mode");
    l.finish(1350, "confirmed");
    CHECK(!l.pending(), "the outcome closes it");
    l.observe(1400, cmdlog::UNIT, "medium");
    size_t n = l.json(buf, sizeof buf, 2000);
    CHECK(n > 0, "the log fits");
    CHECK(strstr(buf, "\"homekit\":[1,1,1,0]") && strstr(buf, "\"matter\":[1,0,0,1]") && strstr(buf, "\"unit\":[1,0,0,0]"), "counts per source");
    CHECK(strstr(buf, "{\"t\":1000,\"src\":\"homekit\",\"key\":\"2\",\"code\":202,\"err\":\"\",\"out\":\"confirmed\",\"ms\":350}"), "outcome and latency");
    CHECK(strstr(buf, "\"err\":\"unit-already-in-mode\",\"out\":\"refused\""), "a refusal and its reason");
    CHECK(strstr(buf, "\"out\":\"observed\""), "an observed change");
    // bounded: 100 more entries keep the last 32, the pending one overwritten is never finished into another
    l.add(3000, cmdlog::WEB, "1", 202, "");
    for (int i = 0; i < 100; ++i) l.add(4000 + i, cmdlog::SIRI, "3", 429, "tx-budget");
    CHECK(!l.pending(), "a pending entry pushed out of the ring is dropped");
    l.finish(9000, "confirmed");   // must not touch another entry
    n = l.json(buf, sizeof buf, 9000);
    CHECK(n > 0 && l.total() == 104, "total counts every entry");
    CHECK(!strstr(buf, "\"out\":\"confirmed\""), "no late outcome lands on another entry");
    int entries = 0; for (const char* q = buf; (q = strstr(q, "{\"t\":")); ++q) ++entries;
    CHECK(entries == 32, "only the last 32 entries");
    CHECK(strstr(buf, "\"siri\":[100,0,0,100]") && strstr(buf, "\"web\":[1,1,0,0]"), "counts survive the ring");
    CHECK(l.json(buf, 64, 9000) == 0, "too small a buffer: 0, nothing usable");
    printf("cmd_log: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
