/*
 * zones_test.c — zones.c on a PC: whether a person falls into a zone by the NPU box. Run — make check-zones.
 *
 * The main case — the box is clipped by the bottom edge of the frame (bottom side exactly 1.0) and the zone is drawn to the very bottom.
 */
#include "../src/core/zones.c"

int ptz_moving(void) { return 0; }
int ptz_pos(int *pan, int *tilt) { *pan = *tilt = 0; return 0; }
void vrec_zone_photo(int src) { (void)src; }
void vrec_zone_seen(int src) { (void)src; }

static int fails, checks;

/* Rectangular zone x0..x1, y0..y1; box r — whether the person is in the zone. */
static void box(const char *what, float x0, float y0, float x1, float y1, float a, float b, float c, float d, int want)
{
    const float r[1][4] = { { a, b, c, d } }, x[4] = { x0, x1, x1, x0 }, y[4] = { y0, y0, y1, y1 };
    struct zone *z = &zs.z[0];

    memset(z, 0, sizeof(*z));
    z->on = z->valid = 1;
    z->mode = Z_PERSON;
    z->sens = 3;
    z->ev = -1;
    z->np = 4;
    memcpy(z->ex, x, sizeof(x));
    memcpy(z->ey, y, sizeof(y));
    zs.nz = zs.on = 1;
    zones_boxes(0, r, 1);
    checks++;
    if ((z->person_t > 0) != want) {
        fails++;
        printf("FAIL %s: %s, expected the opposite\n", what, want ? "not in the zone" : "in the zone");
    }
}

int main(void)
{
    box("cut by the bottom, zone down to the bottom", 0, 0, .5, 1, 0, 0, .39, 1, 1);
    box("cut by the bottom, zone down to 98 %", 0, 0, .5, .98, 0, 0, .39, 1, 1);
    box("cut by the bottom, stands in the other half", .5, 0, 1, 1, 0, 0, .39, 1, 0);
    box("cut by the bottom, zone only at the top", 0, 0, 1, .5, .2, 0, .6, 1, 0);
    box("feet visible, in the zone", .2, .5, .8, .9, .4, .2, .6, .8, 1);
    box("feet visible, below the zone", .2, .1, .8, .7, .4, .2, .6, .8, 0);
    printf("%s  zones: checks %d, failures %d\n", fails ? "FAIL" : "ok", checks, fails);
    return fails != 0;
}
