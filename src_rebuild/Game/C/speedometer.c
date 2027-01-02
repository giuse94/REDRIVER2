#include "driver2.h"

#ifdef FEAT_SPEEDOMETER

#include <math.h>
#include <stdlib.h>

#include "speedometer.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "main.h"
#include "players.h"
#include "cars.h"
#include "overlay.h"
#include "pause.h"
#include "pres.h"
#include "convert.h"
#ifdef FEAT_FUEL
#include "fuel.h"
#endif

#include "PsyX/PsyX_render.h"
#include "PsyX/PsyX_globals.h"

// A dial with the engine revs, the gear in the middle, the speed in big digits and the fuel around it.
// All of its parts are painted once in a texture with the size they have on the screen, so the edges
// are smooth. Then every frame is just a few textured quads.

int gSpeedometer = 0;

#define SPEEDO_RADIUS			38		// of the dark disc, in PSX pixels. Everything else scales from it
#define SPEEDO_BOTTOM			(SCREEN_H - 15)	// in line with the minimap

#define SPEEDO_PI				3.14159265f
#define SPEEDO_DEG(a)			((a) * SPEEDO_PI / 180.0f)

// Angles are in degrees, 0 is straight up, positive is clockwise. Sizes are parts of the radius
#define REVS_START				-140.0f
#define REVS_STEP				30.0f	// for 1000 rpm
#define REVS_MAX				8
#define REVS_RED				6.5f
#define REVS_RADIUS				0.765f
#define REVS_WIDTH				0.075f

#define FUEL_START				-144.0f
#define FUEL_SWEEP				108.0f
#define FUEL_RADIUS				1.13f
#define FUEL_WIDTH				0.07f
#define FUEL_RESERVE			0.15f	// same as in fuel.c

#define LAMP_RADIUS				0.1f

// The top of every gear is about 23400 in the units of the game, it's where the red zone starts.
// In the air it's 30719, the end of the scale
#define REVS_IDLE				800
#define REVS_GEAR_TOP			23400
#define REVS_GEAR_TOP_RPM		6500

// The game has no real world unit. A typical car has a wheelbase of about 429 world units,
// which makes a metre about 145 units. Physics run at 30 frames per second.
// 1024 is 1.0
#define SPEED_TO_KMH			763
#define SPEED_TO_MPH			474

// texture coordinates are bytes, so this is the width of the texture
#define ATLAS_UNITS				256

enum SPEEDO_CELL_ID
{
	CELL_DIAL = 0,
	CELL_ARCS,			// revs and fuel at the maximum
	CELL_PUMP,
	CELL_LAMP_OFF,
	CELL_LAMP_ON,		// fuel is in reserve
	CELL_NO_DIGIT,		// dark zero on the left of the speed
	CELL_SPEED,			// 10 digits
	CELL_GEAR = CELL_SPEED + 10,	// reverse and 4 gears

	NUM_SPEEDO_CELLS = CELL_GEAR + 5
};

// a part of the texture
struct SPEEDO_CELL
{
	int u0, v0, u1, v1;
	int x, y;			// the origin of the part, in texture pixels
};

struct SPEEDO_BRUSH
{
	u_char r, g, b;
	float alpha;
	int fade;			// the arc gets brighter along the scale
};

// the distance from the border in pixels, negative is inside
typedef float (*SPEEDO_SHAPE)(float x, float y, const float* p);

static const SPEEDO_BRUSH brushDisc = { 34, 26, 24, 0.5f, 0 };
static const SPEEDO_BRUSH brushShadow = { 0, 0, 0, 0.45f, 0 };
static const SPEEDO_BRUSH brushLight = { 255, 246, 226, 1.0f, 0 };
static const SPEEDO_BRUSH brushMinor = { 255, 246, 226, 0.45f, 0 };
static const SPEEDO_BRUSH brushTrack = { 255, 246, 226, 0.2f, 0 };
static const SPEEDO_BRUSH brushRed = { 255, 74, 36, 1.0f, 0 };
static const SPEEDO_BRUSH brushRedTrack = { 255, 74, 36, 0.35f, 0 };
static const SPEEDO_BRUSH brushUnit = { 196, 170, 130, 1.0f, 0 };
static const SPEEDO_BRUSH brushLampBorder = { 80, 80, 80, 1.0f, 0 };
static const SPEEDO_BRUSH brushLampOff = { 48, 30, 0, 1.0f, 0 };
static const SPEEDO_BRUSH brushLampOn = { 255, 160, 0, 1.0f, 0 };
static const SPEEDO_BRUSH brushRevs = { 255, 246, 226, 1.0f, 1 };
static const SPEEDO_BRUSH brushRevsRed = { 255, 74, 36, 1.0f, 1 };

static TextureID speedoTexture = 0;
static SPEEDO_CELL speedoCells[NUM_SPEEDO_CELLS];

static int atlasPixel;			// pixels for one unit of texture coordinates
static int atlasHeight;			// in units
static int atlasU, atlasV, atlasRow;
static u_char* atlasPixels = NULL;

// what the texture was made for
static int atlasRadius = 0;
static int atlasMph = 0;
static int atlasFuel = 0;

//-------------------------------------------------------------
// Shapes
//-------------------------------------------------------------

// MIN and MAX are only for integers
static float MinF(float a, float b)
{
	return a < b ? a : b;
}

static float MaxF(float a, float b)
{
	return a > b ? a : b;
}

static float BoxDistance(float x, float y, float x0, float y0, float x1, float y1)
{
	return MaxF(MaxF(x0 - x, x - x1), MaxF(y0 - y, y - y1));
}

// a line with square ends
static float LineDistance(float x, float y, float x0, float y0, float x1, float y1, float half)
{
	float dx = x1 - x0;
	float dy = y1 - y0;
	float length = sqrtf(dx * dx + dy * dy);
	float along, across;

	dx /= length;
	dy /= length;

	along = (x - x0) * dx + (y - y0) * dy;
	across = (x - x0) * dy - (y - y0) * dx;

	return MaxF(fabsf(across) - half, MaxF(-along, along - length));
}

// a part of a ring between two angles, with square ends
static float ArcDistance(float x, float y, float radius, float half, float start, float end)
{
	float distance = sqrtf(x * x + y * y);
	float ring = fabsf(distance - radius) - half;
	float angle, side;

	// most of the pixels are far from the ring, and the angle is slow
	if (ring > 1.0f)
		return ring;

	angle = atan2f(x, -y) - SPEEDO_DEG((start + end) * 0.5f);

	// to -PI..PI from the middle of the arc
	angle -= floorf(angle / (SPEEDO_PI * 2.0f) + 0.5f) * SPEEDO_PI * 2.0f;
	side = distance * sinf(MinF(fabsf(angle) - SPEEDO_DEG((end - start) * 0.5f), SPEEDO_PI * 0.5f));

	return MaxF(ring, side);
}

static float RingDistance(float x, float y, float radius, float half)
{
	return fabsf(sqrtf(x * x + y * y) - radius) - half;
}

static float GetGlyphWidth(char chr)
{
	switch (chr)
	{
		case 'M':
			return 0.92f;
		case 'H':
		case 'K':
			return 0.68f;
		case '/':
			return 0.5f;
	}

	return 0.64f;
}

// Letters are one unit high, made of lines and arcs as wide as the stroke.
// The rest is cut by the box of the letter, which gives flat ends
static float GlyphDistance(char chr, float x, float y, float stroke)
{
	float h = stroke * 0.5f;
	float w = GetGlyphWidth(chr);
	float box = BoxDistance(x, y, 0.0f, 0.0f, w, 1.0f);
	float top = (1.0f + stroke) * 0.5f * 0.47f;		// circles of 3 and 8
	float bottom = (1.0f + stroke) * 0.5f * 0.53f;
	float d = 1000.0f;
	float r, sx, sy;

	// it's 6 turned around
	if (chr == '9')
	{
		x = w - x;
		y = 1.0f - y;
	}

	switch (chr)
	{
		case '0':
			r = w * 0.5f - h;
			sy = MinF(MaxF(y, w * 0.5f), 1.0f - w * 0.5f);
			d = RingDistance(x - w * 0.5f, y - sy, r, h);
			break;
		case '1':
			d = LineDistance(x, y, 0.38f, 0.0f, 0.38f, 1.0f, h);
			d = MinF(d, MaxF(LineDistance(x, y, 0.48f, -0.02f, 0.12f, 0.24f, h * 0.9f), x - 0.38f));
			break;
		case '2':
			r = 0.31f - h;
			d = ArcDistance(x - 0.32f, y - 0.31f, r, h, -85.0f, 131.0f);
			sx = 0.32f + r * 0.755f;
			sy = 0.31f + r * 0.656f;
			d = MinF(d, LineDistance(x, y, sx + 0.017f, sy - 0.02f, sx - (1.1f - sy) * 0.869f, 1.1f, h));
			d = MinF(d, BoxDistance(x, y, 0.0f, 1.0f - stroke, w, 1.0f));
			break;
		case '3':
			d = ArcDistance(x - 0.3f, y - top, top - h, h, -70.0f, 180.0f);
			d = MinF(d, ArcDistance(x - 0.3f, y - 1.0f + bottom, bottom - h, h, 0.0f, 250.0f));
			d = MinF(d, BoxDistance(x, y, 0.2f, top * 2.0f - stroke, 0.34f, top * 2.0f));
			break;
		case '4':
			d = BoxDistance(x, y, 0.42f - h, 0.0f, 0.42f + h, 1.0f);
			d = MinF(d, BoxDistance(x, y, 0.0f, 0.8f - stroke, w, 0.8f));
			d = MinF(d, MaxF(LineDistance(x, y, 0.44f, -0.06f, 0.06f, 0.72f, h), x - 0.42f));
			break;
		case '5':
			d = BoxDistance(x, y, 0.13f, 0.0f, 0.6f, stroke);
			d = MinF(d, LineDistance(x, y, 0.13f + h, 0.0f, 0.1f + h, 0.53f, h));
			d = MinF(d, ArcDistance(x - 0.3f, y - 0.67f, 0.33f - h, h, -35.0f, 240.0f));
			break;
		case '6':
		case '9':
			r = 0.32f - h;
			d = RingDistance(x - 0.32f, y - 0.68f, r, h);
			sx = 0.32f - r * 0.866f;
			sy = 0.68f - r * 0.5f;
			d = MinF(d, LineDistance(x, y, sx, sy, sx + (sy + 0.1f) * 0.577f, -0.1f, h));
			break;
		case '7':
			d = BoxDistance(x, y, 0.0f, 0.0f, w, stroke);
			d = MinF(d, LineDistance(x, y, w - h * 0.7f, -0.05f, 0.18f, 1.05f, h));
			break;
		case '8':
			d = RingDistance(x - 0.32f, y - top, top - h, h);
			d = MinF(d, RingDistance(x - 0.32f, y - 1.0f + bottom, bottom - h, h));
			break;
		case 'R':
		case 'P':
			r = 0.29f;
			d = BoxDistance(x, y, 0.0f, 0.0f, stroke, 1.0f);
			d = MinF(d, ArcDistance(x - 0.31f, y - r, r - h, h, 0.0f, 180.0f));
			d = MinF(d, BoxDistance(x, y, 0.0f, 0.0f, 0.315f, stroke));
			d = MinF(d, BoxDistance(x, y, 0.0f, r * 2.0f - stroke, 0.315f, r * 2.0f));

			if (chr == 'R')
				d = MinF(d, MaxF(LineDistance(x, y, 0.2f, 0.4f, 0.56f, 1.06f, h), r * 2.0f - stroke - y));
			break;
		case 'M':
			d = BoxDistance(x, y, 0.0f, 0.0f, stroke, 1.0f);
			d = MinF(d, BoxDistance(x, y, w - stroke, 0.0f, w, 1.0f));
			d = MinF(d, MaxF(LineDistance(x, y, h, -0.05f, w * 0.5f, 0.85f, h), x - w * 0.5f));
			d = MinF(d, MaxF(LineDistance(x, y, w - h, -0.05f, w * 0.5f, 0.85f, h), w * 0.5f - x));
			break;
		case 'H':
			d = BoxDistance(x, y, 0.0f, 0.0f, stroke, 1.0f);
			d = MinF(d, BoxDistance(x, y, w - stroke, 0.0f, w, 1.0f));
			d = MinF(d, BoxDistance(x, y, 0.0f, 0.5f - h, w, 0.5f + h));
			break;
		case 'K':
			d = BoxDistance(x, y, 0.0f, 0.0f, stroke, 1.0f);
			d = MinF(d, LineDistance(x, y, 0.64f, -0.05f, 0.04f, 0.65f, h));
			d = MinF(d, LineDistance(x, y, 0.25f, 0.36f, 0.64f, 1.05f, h));
			break;
		case '/':
			d = LineDistance(x, y, 0.5f - h, -0.05f, h, 1.05f, h);
			break;
	}

	return MaxF(d, box);
}

// p: character, height, stroke, slant
static float GlyphShape(float x, float y, const float* p)
{
	float gx = x / p[1] + (y / p[1] - 0.5f) * p[3];

	return GlyphDistance((char)p[0], gx, y / p[1], p[2]) * p[1];
}

// p: radius
static float DiscShape(float x, float y, const float* p)
{
	return sqrtf(x * x + y * y) - p[0];
}

// p: radius, half width, start, end
static float ArcShape(float x, float y, const float* p)
{
	return ArcDistance(x, y, p[0], p[1], p[2], p[3]);
}

// p: radius, half width
static float RingShape(float x, float y, const float* p)
{
	return RingDistance(x, y, p[0], p[1]);
}

// p: x0, y0, x1, y1, half width
static float LineShape(float x, float y, const float* p)
{
	return LineDistance(x, y, p[0], p[1], p[2], p[3], p[4]);
}

// p: height
static float PumpShape(float x, float y, const float* p)
{
	float d;

	x /= p[0];
	y /= p[0];

	d = BoxDistance(x, y, 0.07f, 0.0f, 0.57f, 0.9f);
	d = MaxF(d, -BoxDistance(x, y, 0.17f, 0.12f, 0.47f, 0.4f));
	d = MinF(d, BoxDistance(x, y, 0.0f, 0.88f, 0.64f, 1.0f));

	// hose
	d = MinF(d, LineDistance(x, y, 0.56f, 0.5f, 0.72f, 0.5f, 0.045f));
	d = MinF(d, LineDistance(x, y, 0.72f, 0.455f, 0.72f, 0.78f, 0.045f));
	d = MinF(d, LineDistance(x, y, 0.675f, 0.78f, 0.885f, 0.78f, 0.045f));
	d = MinF(d, LineDistance(x, y, 0.84f, 0.8f, 0.84f, 0.27f, 0.045f));
	d = MinF(d, LineDistance(x, y, 0.865f, 0.3f, 0.66f, 0.07f, 0.045f));

	return d * p[0];
}

//-------------------------------------------------------------
// Texture
//-------------------------------------------------------------

// Sizes are in pixels, from the origin of the cell
static void AddCell(int id, float left, float top, float right, float bottom)
{
	SPEEDO_CELL* cell = &speedoCells[id];
	int width = (int)ceilf((left + right + 4.0f) / atlasPixel) + 1;
	int height = (int)ceilf((top + bottom + 4.0f) / atlasPixel) + 1;

	if (atlasU + width >= ATLAS_UNITS)
	{
		atlasU = 0;
		atlasV += atlasRow;
		atlasRow = 0;
	}

	cell->u0 = atlasU;
	cell->v0 = atlasV;
	cell->u1 = atlasU + width;
	cell->v1 = atlasV + height;
	cell->x = (atlasU + 1) * atlasPixel + (int)ceilf(left) + 1;
	cell->y = (atlasV + 1) * atlasPixel + (int)ceilf(top) + 1;

	atlasU += width + 1;
	atlasRow = MAX(atlasRow, height + 1);
}

// Paints over what is already in the cell. Shape is at [x, y], size is how far it goes from there
static void Paint(int id, float x, float y, float size, SPEEDO_SHAPE shape, const float* p, const SPEEDO_BRUSH* brush)
{
	SPEEDO_CELL* cell = &speedoCells[id];
	u_char* pixel;
	float px, py, alpha, under, total;
	int i, j, c;
	int x0, y0, x1, y1;
	u_char colour[3];

	colour[0] = brush->r;
	colour[1] = brush->g;
	colour[2] = brush->b;

	// don't touch the other cells
	x0 = MAX(cell->u0 * atlasPixel, cell->x + (int)floorf(x - size) - 1);
	y0 = MAX(cell->v0 * atlasPixel, cell->y + (int)floorf(y - size) - 1);
	x1 = MIN((cell->u1 + 1) * atlasPixel, cell->x + (int)ceilf(x + size) + 1);
	y1 = MIN((cell->v1 + 1) * atlasPixel, cell->y + (int)ceilf(y + size) + 1);

	for (j = y0; j < y1; j++)
	{
		pixel = atlasPixels + (j * ATLAS_UNITS * atlasPixel + x0) * 4;

		for (i = x0; i < x1; i++, pixel += 4)
		{
			px = i + 0.5f - cell->x - x;
			py = j + 0.5f - cell->y - y;

			alpha = 0.5f - shape(px, py, p);

			if (alpha <= 0.0f)
				continue;

			alpha = MinF(alpha, 1.0f) * brush->alpha;

			if (brush->fade)
			{
				float angle = atan2f(px, -py) * 180.0f / SPEEDO_PI;
				float along = (angle - REVS_START) / (REVS_STEP * REVS_MAX);

				alpha *= 0.7f + 0.3f * MaxF(MinF(along * 1.5f, 1.0f), 0.0f);
			}

			under = pixel[3] / 255.0f * (1.0f - alpha);
			total = alpha + under;

			for (c = 0; c < 3; c++)
				pixel[c] = (u_char)((colour[c] * alpha + pixel[c] * under) / total + 0.5f);

			pixel[3] = (u_char)(total * 255.0f + 0.5f);
		}
	}
}

// [x, y] is the top left corner, shadow is its distance or 0
static void PaintGlyph(int id, char chr, float x, float y, float height, float stroke, float slant, float shadow, const SPEEDO_BRUSH* brush)
{
	float p[4] = { (float)chr, height, stroke, slant };

	if (shadow > 0.0f)
		Paint(id, x + shadow, y + shadow, height * 1.2f, GlyphShape, p, &brushShadow);

	Paint(id, x, y, height * 1.2f, GlyphShape, p, brush);
}

static void PaintArc(int id, float radius, float width, float start, float end, const SPEEDO_BRUSH* brush)
{
	float p[4] = { radius, width * 0.5f, start, end };

	Paint(id, 0.0f, 0.0f, radius + width, ArcShape, p, brush);
}

// a line which points to the center
static void PaintTick(int id, float angle, float inner, float outer, float width, const SPEEDO_BRUSH* brush)
{
	float sn = sinf(SPEEDO_DEG(angle));
	float cs = cosf(SPEEDO_DEG(angle));
	float middle = (inner + outer) * 0.5f;
	float half = (outer - inner) * 0.5f;
	float p[5] = { -sn * half, cs * half, sn * half, -cs * half, width * 0.5f };

	Paint(id, sn * middle, -cs * middle, half + width, LineShape, p, brush);
}

// over the fuel arc, where the reserve starts
static void PaintReserve(int id, float radius)
{
	PaintTick(id, FUEL_START + FUEL_SWEEP * FUEL_RESERVE,
		radius * (FUEL_RADIUS - FUEL_WIDTH * 0.65f), radius * (FUEL_RADIUS + FUEL_WIDTH * 0.65f), radius * 0.02f, &brushRed);
}

static void PaintDial(float radius, int mph, int fuel)
{
	const SPEEDO_BRUSH* brush;
	const char* unit;
	float p[2];
	float x, y, angle, height, width, end;
	int i;

	end = REVS_START + REVS_STEP * REVS_MAX;

	p[0] = radius;
	Paint(CELL_DIAL, 0.0f, 0.0f, radius, DiscShape, p, &brushDisc);

	// what is left empty by the bright arcs
	PaintArc(CELL_DIAL, radius * REVS_RADIUS, radius * REVS_WIDTH, REVS_START, REVS_START + REVS_STEP * REVS_RED, &brushTrack);
	PaintArc(CELL_DIAL, radius * REVS_RADIUS, radius * REVS_WIDTH, REVS_START + REVS_STEP * REVS_RED, end, &brushRedTrack);

	// ticks
	for (i = 0; i <= REVS_MAX * 2; i++)
	{
		if (i * 0.5f > REVS_RED)
			brush = &brushRed;
		else
			brush = (i & 1) ? &brushMinor : &brushLight;

		PaintTick(CELL_DIAL, REVS_START + REVS_STEP * 0.5f * i, radius * ((i & 1) ? 0.855f : 0.845f),
			radius * ((i & 1) ? 0.905f : 0.94f), radius * ((i & 1) ? 0.02f : 0.029f), brush);
	}

	// numbers
	height = radius * 0.155f;

	for (i = 0; i <= REVS_MAX; i++)
	{
		angle = SPEEDO_DEG(REVS_START + REVS_STEP * i);
		x = sinf(angle) * radius * 0.515f - GetGlyphWidth('0' + i) * height * 0.5f;
		y = -cosf(angle) * radius * 0.515f - height * 0.5f;

		PaintGlyph(CELL_DIAL, '0' + i, x, y, height, 0.17f, 0.0f, radius * 0.008f, i > REVS_RED ? &brushRed : &brushLight);
	}

	// around the gear
	p[0] = radius * 0.28f;
	p[1] = radius * 0.0125f;
	Paint(CELL_DIAL, 0.0f, 0.0f, radius * 0.3f, RingShape, p, &brushLight);

	// unit, aligned to the right as the speed
	unit = mph ? "MPH" : "KM/H";
	height = radius * 0.09f;
	width = 0.0f;

	for (i = 0; unit[i]; i++)
		width += (GetGlyphWidth(unit[i]) + 0.22f) * height;

	x = radius * 0.88f - width;

	for (i = 0; unit[i]; i++)
	{
		PaintGlyph(CELL_DIAL, unit[i], x, radius * 0.26f, height, 0.17f, 0.0f, 0.0f, &brushUnit);
		x += (GetGlyphWidth(unit[i]) + 0.22f) * height;
	}

	if (fuel)
	{
		PaintArc(CELL_DIAL, radius * FUEL_RADIUS, radius * FUEL_WIDTH, FUEL_START, FUEL_START + FUEL_SWEEP, &brushTrack);
		PaintReserve(CELL_DIAL, radius);
	}
}

static void DestroySpeedoTexture(void)
{
	if (speedoTexture)
		GR_DestroyTexture(speedoTexture);

	speedoTexture = 0;
	atlasRadius = 0;
}

// Radius is in pixels of the window. Returns 0 if there is no texture
static int UpdateSpeedoTexture(int pixelRadius, int mph, int fuel)
{
	float radius = (float)pixelRadius;
	float height, p[1];
	int i, size;

	if (speedoTexture && atlasRadius == pixelRadius && atlasMph == mph && atlasFuel == fuel)
		return 1;

	DestroySpeedoTexture();

	// the first two cells stay in the same row
	atlasPixel = (int)(radius * 4.6f / (ATLAS_UNITS - 12)) + 1;
	atlasU = atlasV = atlasRow = 0;

	AddCell(CELL_DIAL, radius * 1.2f, radius, radius, radius);
	AddCell(CELL_ARCS, radius * 1.26f, radius, radius * 0.85f, radius);

	// origin is at the top left from here
	height = radius * 0.53f;

	for (i = 0; i < 10; i++)
		AddCell(CELL_SPEED + i, height * 0.15f, 0.0f, height * 0.85f, height * 1.05f);

	AddCell(CELL_NO_DIGIT, height * 0.15f, 0.0f, height * 0.85f, height * 1.05f);
	AddCell(CELL_PUMP, 0.0f, 0.0f, radius * 0.2f, radius * 0.21f);

	// these have it in the middle
	for (i = CELL_LAMP_OFF; i <= CELL_LAMP_ON; i++)
		AddCell(i, radius * LAMP_RADIUS, radius * LAMP_RADIUS, radius * LAMP_RADIUS, radius * LAMP_RADIUS);

	for (i = 0; i < 5; i++)
		AddCell(CELL_GEAR + i, 0.0f, 0.0f, radius * 0.19f, radius * 0.25f);

	atlasHeight = atlasV + atlasRow + 1;

	if (atlasHeight > ATLAS_UNITS)
		return 0;

	size = ATLAS_UNITS * atlasPixel * atlasHeight * atlasPixel * 4;
	atlasPixels = (u_char*)malloc(size);

	if (!atlasPixels)
		return 0;

	memset(atlasPixels, 0, size);

	PaintDial(radius, mph, fuel);

	PaintArc(CELL_ARCS, radius * REVS_RADIUS, radius * REVS_WIDTH, REVS_START, REVS_START + REVS_STEP * REVS_RED, &brushRevs);
	PaintArc(CELL_ARCS, radius * REVS_RADIUS, radius * REVS_WIDTH, REVS_START + REVS_STEP * REVS_RED, REVS_START + REVS_STEP * REVS_MAX, &brushRevsRed);

	PaintArc(CELL_ARCS, radius * FUEL_RADIUS, radius * FUEL_WIDTH, FUEL_START, FUEL_START + FUEL_SWEEP, &brushLight);
	PaintReserve(CELL_ARCS, radius);

	for (i = 0; i < 10; i++)
		PaintGlyph(CELL_SPEED + i, '0' + i, 0.0f, 0.0f, height, 0.205f, 0.22f, radius * 0.02f, &brushLight);

	PaintGlyph(CELL_NO_DIGIT, '0', 0.0f, 0.0f, height, 0.205f, 0.22f, 0.0f, &brushTrack);

	p[0] = radius * 0.19f;
	Paint(CELL_PUMP, radius * 0.01f, radius * 0.01f, p[0], PumpShape, p, &brushShadow);
	Paint(CELL_PUMP, 0.0f, 0.0f, p[0], PumpShape, p, &brushLight);

	for (i = CELL_LAMP_OFF; i <= CELL_LAMP_ON; i++)
	{
		p[0] = radius * LAMP_RADIUS;
		Paint(i, 0.0f, 0.0f, p[0], DiscShape, p, &brushLampBorder);

		p[0] = radius * LAMP_RADIUS * 0.84f;
		Paint(i, 0.0f, 0.0f, p[0], DiscShape, p, i == CELL_LAMP_ON ? &brushLampOn : &brushLampOff);
	}

	for (i = 0; i < 5; i++)
		PaintGlyph(CELL_GEAR + i, i ? '0' + i : 'R', 0.0f, 0.0f, radius * 0.23f, 0.2f, 0.0f, radius * 0.012f, &brushLight);

	speedoTexture = GR_CreateRGBATexture(ATLAS_UNITS * atlasPixel, atlasHeight * atlasPixel, atlasPixels);

	free(atlasPixels);
	atlasPixels = NULL;

	atlasRadius = pixelRadius;
	atlasMph = mph;
	atlasFuel = fuel;

	return speedoTexture != 0;
}

//-------------------------------------------------------------
// Drawing. What is added first is drawn over the rest
//-------------------------------------------------------------

static void SetSpeedoTexture(int enabled)
{
	DR_PSYX_TEX* tex = (DR_PSYX_TEX*)current->primptr;

	if (enabled)
		SetPsyXTexture(tex, speedoTexture, ATLAS_UNITS, atlasHeight);
	else
		SetPsyXTexture(tex, 0, 0, 0);

	addPrim(current->ot + 1, tex);
	current->primptr += sizeof(DR_PSYX_TEX);
}

// Draws a part of the texture without scaling it, with the origin of the cell at [x, y] of the window.
// Psy-X adds a half to texture coordinates
static void AddSpeedoPoly(SPEEDO_CELL* cell, int x, int y, const int* u, const int* v)
{
	POLY_FT4* poly = (POLY_FT4*)current->primptr;
	float scaleX = 240.0f / g_windowHeight;
	float scaleY = (float)SCREEN_H / g_windowHeight;
	float px[4], py[4];
	int i;

	for (i = 0; i < 4; i++)
	{
		px[i] = (x + (u[i] + 0.5f) * atlasPixel - cell->x - g_windowWidth * 0.5f) * scaleX + 160.0f;
		py[i] = (y + (v[i] + 0.5f) * atlasPixel - cell->y) * scaleY;
	}

	setPolyFT4(poly);
	setSemiTrans(poly, 1);
	setRGB0(poly, 128, 128, 128);

	poly->clut = 0;
	poly->tpage = fonttpage;

	setXY4(poly, px[0], py[0], px[1], py[1], px[2], py[2], px[3], py[3]);
	setUV4(poly, u[0], v[0], u[1], v[1], u[2], v[2], u[3], v[3]);

	addPrim(current->ot + 1, poly);
	current->primptr += sizeof(POLY_FT4);
}

static void DrawCell(int id, int x, int y)
{
	SPEEDO_CELL* cell = &speedoCells[id];
	int u[4] = { cell->u0, cell->u1, cell->u0, cell->u1 };
	int v[4] = { cell->v0, cell->v0, cell->v1, cell->v1 };

	AddSpeedoPoly(cell, x, y, u, v);
}

// Texture coordinates are not precise enough for a smooth movement. But the cut can start and end anywhere
// outside of the arc, so this looks for the coordinates which are nearest to the line
static void GetCutPoint(SPEEDO_CELL* cell, float angle, float minRadius, float maxRadius, int* outU, int* outV)
{
	float sn = sinf(SPEEDO_DEG(angle));
	float cs = cosf(SPEEDO_DEG(angle));
	float best = 1000.0f;
	float radius, distance;
	int u, v;

	for (radius = minRadius; radius <= maxRadius; radius += atlasPixel * 0.5f)
	{
		u = (int)floorf((cell->x + sn * radius) / atlasPixel);
		v = (int)floorf((cell->y - cs * radius) / atlasPixel);

		distance = fabsf(((u + 0.5f) * atlasPixel - cell->x) * cs + ((v + 0.5f) * atlasPixel - cell->y) * sn);

		if (distance < best)
		{
			best = distance;
			*outU = MIN(MAX(u, 0), ATLAS_UNITS - 1);
			*outV = MIN(MAX(v, 0), ATLAS_UNITS - 1);
		}
	}
}

// Draws the first part of an arc. Radius and width are parts of the radius of the dial
static void DrawArc(int x, int y, float radius, float width, float start, float end)
{
	SPEEDO_CELL* cell = &speedoCells[CELL_ARCS];
	float inner, outer, angle;
	int u[4], v[4];

	inner = (radius - width * 0.5f) * atlasRadius - 1.0f;
	outer = (radius + width * 0.5f) * atlasRadius + 1.0f;

	// the smooth end of the arc is a bit before the start
	angle = start - 2.0f;
	GetCutPoint(cell, angle, inner - atlasRadius * 0.07f, inner, &u[0], &v[0]);
	GetCutPoint(cell, angle, outer * 1.02f, outer + atlasRadius * 0.07f, &u[1], &v[1]);

	while (angle < end)
	{
		angle = MinF(angle + 15.0f, end);

		GetCutPoint(cell, angle, inner - atlasRadius * 0.07f, inner, &u[2], &v[2]);
		GetCutPoint(cell, angle, outer * 1.02f, outer + atlasRadius * 0.07f, &u[3], &v[3]);

		AddSpeedoPoly(cell, x, y, u, v);

		u[0] = u[2];
		v[0] = v[2];
		u[1] = u[3];
		v[1] = v[3];
	}
}

// how far the scale goes, 1 is 1000 rpm
static float GetShownRevs(CAR_DATA* cp, int engineOn)
{
	int rpm = MAX(cp->hd.revs, 0);

	if (engineOn)
		rpm = REVS_IDLE + rpm * (REVS_GEAR_TOP_RPM - REVS_IDLE) / REVS_GEAR_TOP;
	else
		rpm = rpm * REVS_GEAR_TOP_RPM / REVS_GEAR_TOP;

	return MinF(rpm / 1000.0f, (float)REVS_MAX);
}

static int IsSpeedometerVisible(void)
{
	// there is no space for it in split screen
	if (gSpeedometer == 0 || NumPlayers > 1 || gShowMap != 0 || !gDoOverlays || g_windowHeight <= 0)
		return 0;

	return MainPlayer.playerType == PLAYER_TYPE_CAR && MainPlayer.playerCarId >= 0;
}

// Where the free space over the dial ends
int GetSpeedometerTop(void)
{
	if (!IsSpeedometerVisible())
		return SCREEN_H;

	return SPEEDO_BOTTOM - SPEEDO_RADIUS * 21 / 10;
}

void DrawSpeedometer(void)
{
	CAR_DATA* cp;
	float scale, radius, height;
	float revs, fuel;
	int vx, vz;
	int speed, forward, gear;
	int i, x, y, cx, cy;
	int showFuel = 0;
	int engineOn = 1;

	if (!IsSpeedometerVisible())
		return;

	cp = &car_data[MainPlayer.playerCarId];
	fuel = 0.0f;

#ifdef FEAT_FUEL
	if (IsFuelBarVisible())
	{
		showFuel = 1;
		fuel = GetFuelLevel(cp) / (float)ONE;
		engineOn = fuel > 0.0f;
	}
#endif

	// PSX pixels are square with 240 lines
	scale = g_windowHeight / 240.0f;

	if (!UpdateSpeedoTexture((int)(SPEEDO_RADIUS * scale + 0.5f), gSpeedometer == 2, showFuel))
		return;

	radius = (float)atlasRadius;

	// fuel is out of the disc
	cx = (int)((gOverlayXPos - 160) * scale + g_windowWidth * 0.5f + radius * (showFuel ? FUEL_RADIUS + FUEL_WIDTH * 0.5f : 1.0f) + 0.5f);
	cy = (int)(SPEEDO_BOTTOM * (float)g_windowHeight / SCREEN_H - radius * (showFuel ? 1.1f : 1.0f) + 0.5f);

	// Real velocity of the car body, in 1/16 of world unit per frame.
	// hd.wheel_speed can't be used since it's faked when the car is airborne
	vx = cp->st.n.linearVelocity[0] >> 8;
	vz = cp->st.n.linearVelocity[2] >> 8;

	// don't overflow
	vx = MAX(MIN(vx, 32000), -32000);
	vz = MAX(MIN(vz, 32000), -32000);

	speed = SquareRoot0(vx * vx + vz * vz) * (gSpeedometer == 2 ? SPEED_TO_MPH : SPEED_TO_KMH) / 1024;
	speed = MIN((speed + 8) / 16, 999);

	forward = FIXEDH(vx * RSIN(cp->hd.direction)) + FIXEDH(vz * RCOS(cp->hd.direction));
	gear = forward < -16 ? 0 : MIN(MAX(cp->hd.gear, 0), 3) + 1;

	SetSpeedoTexture(0);

	// speed
	height = radius * 0.53f;
	x = cx + (int)(radius * 0.82f - height * 0.64f);
	y = cy + (int)(radius * 0.48f);

	for (i = 0; i < 3; i++)
	{
		if (i > 0 && speed == 0)
			DrawCell(CELL_NO_DIGIT, x, y);
		else
			DrawCell(CELL_SPEED + speed % 10, x, y);

		speed /= 10;
		x -= (int)(height * 0.76f);
	}

	// gear
	height = radius * 0.23f;
	DrawCell(CELL_GEAR + gear, cx - (int)(height * 0.32f + 0.5f), cy - (int)(height * 0.5f + 0.5f));

	// revs
	revs = GetShownRevs(cp, engineOn);

	// go over the smooth end of the arc at the maximum
	if (revs > 0.0f)
		DrawArc(cx, cy, REVS_RADIUS, REVS_WIDTH, REVS_START, REVS_START + REVS_STEP * revs + (revs >= REVS_MAX ? 2.0f : 0.0f));

	// fuel
	if (showFuel)
	{
		DrawCell(CELL_PUMP, cx - (int)(radius * 0.645f), cy + (int)(radius * 0.9f));
		DrawCell(fuel <= FUEL_RESERVE ? CELL_LAMP_ON : CELL_LAMP_OFF, cx - (int)(radius * 0.82f), cy + (int)(radius * 0.995f));

		if (fuel > 0.0f)
			DrawArc(cx, cy, FUEL_RADIUS, FUEL_WIDTH, FUEL_START, FUEL_START + FUEL_SWEEP * fuel + (fuel >= 1.0f ? 2.0f : 0.0f));
	}

	DrawCell(CELL_DIAL, cx, cy);

	SetSpeedoTexture(1);
}

#endif // FEAT_SPEEDOMETER
