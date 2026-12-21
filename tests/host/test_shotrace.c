#include "shotrace.h"
#include <assert.h>

static shotrace_ring_t ring;
static char buf[SHOTRACE_JSON_CAP];
static bool get_one(uint64_t seq, shotrace_event_t *e)
{
    return shotrace_read(&ring, seq, e);
}

static void check(uint64_t since, const char *expected)
{
    size_t n = shotrace_format(since, ring.latest, 100, get_one, buf, sizeof(buf));
    assert(n == strlen(expected));
    assert(strcmp(buf, expected) == 0);
}

int main(void)
{
    uint8_t packet[258] = {0};
    uint32_t off, bins, seconds;
    assert(shotrace_hist(packet, sizeof(packet), 8192, &off, &bins) && off == 0 && bins == 64);
    packet[0] = 0xc0; packet[1] = 31;
    assert(shotrace_hist(packet, 258, 8192, &off, &bins) && off + bins == 8192);
    packet[0]++;
    assert(!shotrace_hist(packet, 258, 8192, &off, &bins));
    assert(!shotrace_hist(packet, 257, 8192, &off, &bins));
    assert(!shotrace_hist(packet, 2, 8192, &off, &bins));
    packet[2] = 0x12; packet[3] = 0x80;
    assert(!shotrace_stat(packet, 9, &seconds));
    assert(shotrace_stat(packet, 10, &seconds) && seconds == 0x80121fc1u);
    assert(shotrace_collecting((const uint8_t *)"-ok collecting", 14));
    assert(shotrace_collecting((const uint8_t *)"\r\n-ok collecting\r\n", 18));
    assert(!shotrace_collecting((const uint8_t *)"-ok collectingx", 15));
    assert(!shotrace_collecting((const uint8_t *)"-ok", 3));
    check(0, "{\"now_us\":100,\"oldest\":0,\"latest\":0,\"lost\":0,\"events\":[]}");
    shotrace_push(&ring, 15, ST_MANUAL_BEGIN, 0);
    shotrace_push(&ring, 16, ST_MANUAL_END, (uint32_t)-1);
    shotrace_push(&ring, 25, ST_STAT, UINT32_MAX);
    check(1, "{\"now_us\":100,\"oldest\":1,\"latest\":3,\"lost\":0,\"events\":[[2,16,\"manual_end\",-1],[3,25,\"stat\",4294967295]]}");
    check(4, "{\"now_us\":100,\"oldest\":1,\"latest\":3,\"lost\":0,\"events\":[]}");
    assert(!shotrace_format(0, 3, 100, get_one, buf, 25));
    for (unsigned i = 0; i < SHOTRACE_CAP; i++) shotrace_push(&ring, i, ST_COMMIT, i);
    shotrace_event_t e;
    assert(!get_one(0, &e) && !get_one(3, &e) && !get_one(260, &e));
    assert(get_one(4, &e) && e.value == 0);
    assert(get_one(259, &e) && e.value == 255);
    assert(!shotrace_format(0, 258, 100, get_one, buf, sizeof(buf))); // overwritten during read
    assert(shotrace_format(1, ring.latest, 300, get_one, buf, sizeof(buf)));
    assert(strstr(buf, "\"oldest\":4,\"latest\":259,\"lost\":2,\"events\":[[4,0,\"commit\",0]"));
    assert(strstr(buf, "[259,255,\"commit\",255]]}"));
    ring.latest = UINT64_MAX - SHOTRACE_CAP;
    for (unsigned i = 0; i < SHOTRACE_CAP; i++) shotrace_push(&ring, UINT64_MAX, ST_COLLECTING, UINT32_MAX);
    assert(shotrace_format(0, ring.latest, UINT64_MAX, get_one, buf, sizeof(buf)));
    puts("shotrace: OK");
    return 0;
}
