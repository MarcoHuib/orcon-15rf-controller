// Host test of adminjson::appendControllers: valid JSON whichever entries are skipped, and no overflow.
#include "admin_json.h"
#include <cstdio>
#include <cstring>
#include <string>

struct Entry { const char* id; bool admin; };
static int failures = 0, checks = 0;
static void check(bool ok, const char* what) { ++checks; if (!ok) { ++failures; printf("FAIL %s\n", what); } }
static std::string list(const Entry* e, int n, size_t cap = 400) {
    char out[400] = "[";
    const int at = adminjson::appendControllers(out, cap, 1, e, n);
    if (at <= 0 || size_t(at) + 2 > cap) return "<overflow>";
    strcpy(out + at, "]");
    return out;
}

int main() {
    const Entry a{"A1B2C3D4-0000-1111-2222-333344445555", true}, b{"B1", false}, quote{"x\"y", false}, slash{"x\\y", false},
                ctrl{"x\ny", false};
    const Entry none[] = {a};
    check(list(none, 0) == "[]", "no controllers: []");
    check(list(none, 1) == "[{\"id\":\"A1B2C3D4-0000-1111-2222-333344445555\",\"admin\":true}]", "one plain controller");
    const Entry firstSkipped[] = {quote, b};
    check(list(firstSkipped, 2) == "[{\"id\":\"B1\",\"admin\":false}]", "a skipped first entry leaves no leading comma (the fix)");
    const Entry middle[] = {a, slash, b};
    check(list(middle, 3) == "[{\"id\":\"A1B2C3D4-0000-1111-2222-333344445555\",\"admin\":true},{\"id\":\"B1\",\"admin\":false}]",
          "a skipped middle entry: one comma");
    const Entry allSkipped[] = {quote, slash, ctrl};
    check(list(allSkipped, 3) == "[]", "quote, backslash and control identifiers are all left out");
    const Entry lastSkipped[] = {b, ctrl};
    check(list(lastSkipped, 2) == "[{\"id\":\"B1\",\"admin\":false}]", "a skipped last entry: no trailing comma");
    const Entry many[] = {a, a, a, a, a, a, a, a};
    check(list(many, 8, 120) == "<overflow>", "a list that does not fit is reported, never written past the buffer");
    printf("admin_json: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
