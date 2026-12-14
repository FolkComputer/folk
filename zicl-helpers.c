#include "zicl-helpers.h"

void folkZiclAssert(int rc) {
    if (rc != 0) {
        fprintf(stderr, "folk: could not allocate (zicl status %d)\n", rc);
        abort();
    }
}

const char *ziclString(Zicl_Val val) {
    const char *str = Zicl_String(val);
    if (!str) folkZiclAssert(ZICL_OOM);
    return str;
}

const char *ziclGetString(Zicl_Val value, int *len) {
    const char *str = Zicl_GetString(value, len);
    if (!str) folkZiclAssert(ZICL_OOM);
    return str;
}

int ziclEquals(Zicl_Val a, Zicl_Val b) {
    int out; folkZiclAssert(Zicl_Equals(a, b, &out));
    return out;
}
