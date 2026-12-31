// SPDX-License-Identifier: GPL-2.0-only
/* FT3518, 0x5452, standard register window 0x00..0x3e. */
#define FT3518_SLOTS 10
#define FT3518_FRAME_LEN (3 + 6 * FT3518_SLOTS)

struct ft3518_frame {
	unsigned int active, up;
	struct {
		unsigned int x, y;
	} point[FT3518_SLOTS];
};

/* The count describes live fingers only. Lift records may precede them.
 * Reject corrupt or partial frames atomically, before changing input state.
 */
static int ft3518_decode(const unsigned char *data, struct ft3518_frame *f)
{
	unsigned int i, count = data[2], live = 0;

	f->active = f->up = 0;
	if (count > FT3518_SLOTS)
		return -1;
	for (i = 0; i < FT3518_SLOTS; i++) {
		const unsigned char *p = data + 3 + 6 * i;
		unsigned int id = p[2] >> 4, event = p[0] >> 6;
		unsigned int bit;

		if (id >= FT3518_SLOTS)
			break;
		bit = 1U << id;
		if (((f->active | f->up) & bit) || event == 3)
			return -1;
		if (event == 1) {
			f->up |= bit;
			continue;
		}

		f->point[id].x = ((p[0] & 15) << 10) | (p[1] << 2) | (p[4] >> 6);
		f->point[id].y = ((p[2] & 15) << 10) | (p[3] << 2) | ((p[4] >> 4) & 3);
		f->active |= bit;
		live++;
	}
	return live == count ? 0 : -1;
}
