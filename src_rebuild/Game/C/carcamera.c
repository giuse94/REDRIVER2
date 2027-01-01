#include "driver2.h"

#ifdef FEAT_CINEMATIC_CAR_CAMERA

#include "carcamera.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "main.h"
#include "cutscene.h"
#include "convert.h"
#include "camera.h"
#include "players.h"
#include "pedest.h"
#include "objcoll.h"
#include "dr2roads.h"
#include "replays.h"

// Tanner never opens the door: he moves his arms next to the car, then he disappears.
// The camera changes when it happens, so it's enough to hide the door and his legs for 15 steps.

#define CAR_CAMERA_STEPS		15		// length of the animation
#define CAR_CAMERA_TRIES		12		// then the original camera is used
#define CAR_CAMERA_BUG_CHANCE	100		// one time in...

#define CAR_CAMERA_MIN_HEIGHT	35		// from the ground
#define CAR_CAMERA_MAX_LIFT		150		// how much a camera can be moved up if it's under the ground

// A point around the car. Every coordinate is size * scale / 16 + offset
struct SHOT_POINT
{
	short xs, xo;	// half width of the car. Positive is the side opposite to Tanner
	short ys, yo;	// height of the car, from the ground
	short zs, zo;	// half length of the car. Positive is the front
};

enum CAR_SHOT_FLAGS
{
	SHOT_MIRROR = 1,	// can also be used from the other end of the car
	SHOT_FIT = 2,		// less zoom if the car is too long for it
};

struct CAR_SHOT
{
	SHOT_POINT from, to;			// movement of the camera
	SHOT_POINT lookFrom, lookTo;	// what it looks at
	short lens;						// 256 is the usual one, more is zoomed
	short roll;
	int flags;
};

static const CAR_SHOT carShots[] =
{
	// low hero, over the hood
	{ { 16, 170, 0, 45, 16, 140 }, { 16, 150, 0, 45, 16, 70 }, { 0, 0, 13, 0, 2, 0 }, { 0, 0, 13, 0, 2, 0 }, 200, 0, 0 },
	// along the side, from the tail light or from the headlight
	{ { 16, 60, 0, 90, -16, -260 }, { 16, 50, 0, 80, -16, -200 }, { 16, 0, 0, 110, 8, 0 }, { 16, 0, 0, 110, 8, 0 }, 256, 0, SHOT_MIRROR },
	// long lens
	{ { 16, 2000, 0, 150, 12, 0 }, { 16, 2000, 0, 150, 6, 0 }, { 0, 0, 8, 0, 0, 0 }, { 0, 0, 8, 0, 0, 0 }, 800, 0, SHOT_MIRROR | SHOT_FIT },
	// crane
	{ { 16, 1100, 16, 480, -16, -150 }, { 16, 800, 16, 180, -16, 0 }, { 0, 0, 8, 0, 0, 0 }, { 0, 0, 8, 0, 0, 0 }, 300, 0, SHOT_MIRROR },
	// dutch angle
	{ { 16, 330, 16, -50, 16, 330 }, { 16, 270, 16, -50, 16, 270 }, { 0, 0, 9, 0, 2, 0 }, { 0, 0, 9, 0, 2, 0 }, 230, 160, SHOT_MIRROR },
	// dolly along the side
	{ { 16, 420, 0, 130, -12, 0 }, { 16, 420, 0, 130, 10, 0 }, { 0, 0, 9, 0, -4, 0 }, { 0, 0, 9, 0, 4, 0 }, 256, 0, SHOT_MIRROR },
	// push in
	{ { 16, 1000, 12, 0, 12, 0 }, { 16, 400, 12, 0, 7, 0 }, { 0, 0, 9, 0, 0, 0 }, { 0, 0, 9, 0, 0, 0 }, 256, 0, SHOT_MIRROR },
	// wheel
	{ { 16, 190, 0, 55, 16, 50 }, { 16, 150, 0, 50, 16, 20 }, { 16, -10, 0, 65, 9, 0 }, { 16, -10, 0, 65, 9, 0 }, 300, 0, SHOT_MIRROR },
	// grille, looking at the far headlight
	{ { 5, 0, 0, 100, 16, 300 }, { 5, 0, 0, 90, 16, 240 }, { 16, 0, 0, 100, 16, 0 }, { 16, 0, 0, 100, 16, 0 }, 350, 0, 0 },
	// wheel on the side of Tanner, who is behind the camera
	{ { -16, -170, 0, 55, 6, 0 }, { -16, -150, 0, 55, 7, 0 }, { -12, 0, 0, 65, 13, 0 }, { -12, 0, 0, 65, 13, 0 }, 350, 0, SHOT_MIRROR },
};

#define NUM_CAR_SHOTS	(int)(sizeof(carShots) / sizeof(carShots[0]))
#define SHOT_ORIGINAL	NUM_CAR_SHOTS	// it isn't in the table

// Coordinates in which the car is still and Tanner is always on the negative side of X. Y goes up
struct CAR_SPACE
{
	CAR_DATA* cp;
	int side;
	int ground;
	int width, height, length;	// half width, height from the ground, half length
	VECTOR centre;
	VECTOR tanner;				// at his feet
};

struct CAR_CAMERA
{
	int active;
	int startCnt;
	VECTOR from, to;			// in the coordinates of PLAYER::cameraPos
	VECTOR lookFrom, lookTo;
	int lens;
	int roll;
};

int gCinematicCarCamera = 0;

static CAR_CAMERA carCameras[MAX_PLAYERS];
static int lastShot = -1;

// The other ones are used by the simulation, or depend on its steps
static int CameraRandom(int range)
{
	static u_int seed = 0;

	seed = (seed + VSync(-1)) * 1664525 + 1013904223;

	return (seed >> 8 & 0xffff) % range;
}

static int Blend(int a, int b, int t)
{
	return a + (b - a) * t / CAR_CAMERA_STEPS;
}

static void BlendVec(VECTOR* out, VECTOR* a, VECTOR* b, int t)
{
	out->vx = Blend(a->vx, b->vx, t);
	out->vy = Blend(a->vy, b->vy, t);
	out->vz = Blend(a->vz, b->vz, t);
}

static void CarToWorld(CAR_SPACE* space, VECTOR* in, VECTOR* out)
{
	MATRIX* m = (MATRIX*)&space->cp->hd.where;
	int x = in->vx * space->side;

	out->vx = m->t[0] + FIXEDH(m->m[0][0] * x + m->m[0][1] * in->vy + m->m[0][2] * in->vz);
	out->vy = -(m->t[1] + FIXEDH(m->m[1][0] * x + m->m[1][1] * in->vy + m->m[1][2] * in->vz));
	out->vz = m->t[2] + FIXEDH(m->m[2][0] * x + m->m[2][1] * in->vy + m->m[2][2] * in->vz);
}

static void WorldToCar(CAR_SPACE* space, VECTOR* in, VECTOR* out)
{
	MATRIX* m = (MATRIX*)&space->cp->hd.where;
	int x = in->vx - m->t[0];
	int y = -in->vy - m->t[1];
	int z = in->vz - m->t[2];

	out->vx = FIXEDH(m->m[0][0] * x + m->m[1][0] * y + m->m[2][0] * z) * space->side;
	out->vy = FIXEDH(m->m[0][1] * x + m->m[1][1] * y + m->m[2][1] * z);
	out->vz = FIXEDH(m->m[0][2] * x + m->m[1][2] * y + m->m[2][2] * z);
}

static int InitCarSpace(CAR_SPACE* space, CAR_DATA* cp, LPPEDESTRIAN pPed)
{
	CAR_COSMETICS* car_cos = cp->ap.carCos;
	VECTOR pos;

	// on its side
	if (car_cos == NULL || cp->hd.where.m[1][1] < 3000)
		return 0;

	space->cp = cp;
	space->side = 1;

	pos.vx = cp->hd.where.t[0];
	pos.vy = cp->hd.where.t[1];
	pos.vz = cp->hd.where.t[2];
	space->ground = MapHeight(&pos) - pos.vy;

	pos.vx = pPed->position.vx;
	pos.vy = pPed->position.vy + 130;
	pos.vz = pPed->position.vz;
	WorldToCar(space, &pos, &space->tanner);

	if (space->tanner.vx > 0)
	{
		space->side = -1;
		space->tanner.vx = -space->tanner.vx;
	}

	space->centre.vx = -car_cos->cog.vx * space->side;
	space->centre.vy = -car_cos->cog.vy;
	space->centre.vz = -car_cos->cog.vz;

	space->width = car_cos->colBox.vx;
	space->length = car_cos->colBox.vz;
	space->height = space->centre.vy + car_cos->colBox.vy - space->ground;

	return space->height > 0;
}

static void GetShotPoint(CAR_SPACE* space, const SHOT_POINT* point, int mirror, VECTOR* out)
{
	out->vx = space->centre.vx + space->width * point->xs / 16 + point->xo;
	out->vy = space->ground + space->height * point->ys / 16 + point->yo;
	out->vz = space->centre.vz + (space->length * point->zs / 16 + point->zo) * mirror;
}

// Is the line between two points inside of a box?
static int CrossesBox(VECTOR* a, VECTOR* b, VECTOR* lower, VECTOR* upper)
{
	int i, start, end;

	int from[3] = { a->vx, a->vy, a->vz };
	int to[3] = { b->vx, b->vy, b->vz };
	int lo[3] = { lower->vx, lower->vy, lower->vz };
	int hi[3] = { upper->vx, upper->vy, upper->vz };

	start = 0;
	end = ONE;

	for (i = 0; i < 3; i++)
	{
		int d = to[i] - from[i];

		if (d == 0)
		{
			if (from[i] < lo[i] || from[i] > hi[i])
				return 0;
		}
		else
		{
			int t1 = (lo[i] - from[i]) * ONE / d;
			int t2 = (hi[i] - from[i]) * ONE / d;

			start = MAX(start, MIN(t1, t2));
			end = MIN(end, MAX(t1, t2));

			if (start > end)
				return 0;
		}
	}

	return 1;
}

// The collision box is as tall as the roof everywhere, so the hood and the trunk are lowered
static int IsBehindCar(CAR_SPACE* space, VECTOR* camera, VECTOR* point)
{
	VECTOR lower, upper;

	// the body. What can be seen under it is fine
	lower.vx = space->centre.vx - space->width;
	lower.vy = space->ground;
	lower.vz = space->centre.vz - space->length;

	upper.vx = space->centre.vx + space->width;
	upper.vy = space->ground + space->height * 11 / 16;
	upper.vz = space->centre.vz + space->length;

	if (CrossesBox(camera, point, &lower, &upper))
		return 1;

	// the cabin
	lower.vx = space->centre.vx - space->width * 14 / 16;
	lower.vz = space->centre.vz - space->length * 7 / 16;

	upper.vx = space->centre.vx + space->width * 14 / 16;
	upper.vy = space->ground + space->height;
	upper.vz = space->centre.vz + space->length * 7 / 16;

	return CrossesBox(camera, point, &lower, &upper);
}

static int IsOutOfFrame(VECTOR* camera, VECTOR* look, int lens, int roll, VECTOR* point, int radius)
{
	int halfWidth, halfHeight;
	int dx, dy, dz;
	int yaw, pitch;
	int right, up, depth, flat;

	halfWidth = 160;
	halfHeight = 128;

#ifndef PSX
	{
		int screenW, screenH;
		PsyX_GetScreenSize(&screenW, &screenH);

		// 160 is for 4:3
		if (screenH > 0)
			halfWidth = MAX(halfWidth, 120 * screenW / screenH);
	}
#endif

	// any part of the frame can get there
	if (roll != 0)
		halfWidth = halfHeight = halfWidth + halfHeight / 2;

	dx = look->vx - camera->vx;
	dy = look->vy - camera->vy;
	dz = look->vz - camera->vz;

	yaw = ratan2(dx, dz);
	pitch = ratan2(dy, SquareRoot0(dx * dx + dz * dz));

	dx = point->vx - camera->vx;
	dy = point->vy - camera->vy;
	dz = point->vz - camera->vz;

	flat = FIXEDH(dx * RSIN(yaw) + dz * RCOS(yaw));
	right = FIXEDH(dx * RCOS(yaw) - dz * RSIN(yaw));
	depth = FIXEDH(flat * RCOS(pitch) + dy * RSIN(pitch));
	up = FIXEDH(dy * RCOS(pitch) - flat * RSIN(pitch));

	if (depth < -radius)
		return 1;

	depth = MAX(depth, 0);

	return ABS(right) * lens > halfWidth * depth + radius * lens ||
		ABS(up) * lens > halfHeight * depth + radius * lens;
}

// Does this frame hide that the door is closed?
static int KeepsIllusion(CAR_SPACE* space, VECTOR* camera, VECTOR* look, int lens, int roll)
{
	static const short tannerHeights[] = { 20, 65, 105, 180, 250 };

	VECTOR point;
	int i, j;
	int doorSide, doorStart, doorEnd;

	// the door can't be seen from the other side of the car
	doorSide = camera->vx < space->centre.vx - space->width;

	// from the hips down, or all of him if the door can be seen
	for (i = 0; i < (doorSide ? 5 : 3); i++)
	{
		for (j = 0; j < 4; j++)
		{
			point.vx = space->tanner.vx + (j & 1 ? 40 : -40);
			point.vy = space->tanner.vy + tannerHeights[i];
			point.vz = space->tanner.vz + (j & 2 ? 40 : -40);

			if (IsOutOfFrame(camera, look, lens, roll, &point, 30))
				continue;

			if (doorSide || !IsBehindCar(space, camera, &point))
				return 0;
		}
	}

	if (doorSide)
	{
		// cars have it in the middle, big vehicles where he gets in
		doorStart = MIN(space->centre.vz, space->tanner.vz) - space->length * 4 / 16;
		doorEnd = MAX(space->centre.vz, space->tanner.vz) + space->length * 4 / 16;

		for (i = 0; i < 2; i++)
		{
			for (j = 0; j < 3; j++)
			{
				point.vx = space->centre.vx - space->width;
				point.vy = space->ground + space->height * (i * 8 + 4) / 16;
				point.vz = doorStart + (doorEnd - doorStart) * j / 2;

				if (!IsOutOfFrame(camera, look, lens, roll, &point, 20))
					return 0;
			}
		}
	}

	return 1;
}

static int IsBlocked(VECTOR* camera, int checkCars)
{
	VECTOR pos;

	if (!valid_region(camera->vx, camera->vz))
		return 1;

	pos.vx = camera->vx;
	pos.vy = -camera->vy;
	pos.vz = camera->vz;

	if (QuickBuildingCollisionCheck(&pos, 0, 10, 10, 10))
		return 1;

	// high enough to see over them
	if (!checkCars || pos.vy - MapHeight(&pos) > 250)
		return 0;

	// this one wants the height like in the camera
	pos.vy = camera->vy;

	return TannerCarCollisionCheck(&pos, 0, 1);
}

// Move the camera over the ground, if it's just below it
static int LiftCamera(VECTOR* camera)
{
	VECTOR pos;
	int lift;

	pos.vx = camera->vx;
	pos.vy = -camera->vy;
	pos.vz = camera->vz;

	lift = MapHeight(&pos) + CAR_CAMERA_MIN_HEIGHT - pos.vy;

	if (lift > CAR_CAMERA_MAX_LIFT)
		return 0;

	if (lift > 0)
		camera->vy -= lift;

	return 1;
}

// Checks everything between the camera and what it looks at, but not the car itself
static int IsViewClear(CAR_SPACE* space, VECTOR* camera, VECTOR* look)
{
	VECTOR pos, local;
	int i, steps, distance;

	steps = MAX(ABS(camera->vx - look->vx), ABS(camera->vz - look->vz)) / 150 + 1;

	for (i = 0; i < steps; i++)
	{
		pos.vx = camera->vx + (look->vx - camera->vx) * i / steps;
		pos.vy = camera->vy + (look->vy - camera->vy) * i / steps;
		pos.vz = camera->vz + (look->vz - camera->vz) * i / steps;

		WorldToCar(space, &pos, &local);

		// from the sides of the car
		distance = MAX(ABS(local.vx - space->centre.vx) - space->width, ABS(local.vz - space->centre.vz) - space->length);

		if (i > 0 && distance < 30)
			break;

		// too near, it would find the same car
		if (IsBlocked(&pos, i == 0 || distance > 90))
			return 0;
	}

	return 1;
}

static int SetupShot(CAR_CAMERA* cam, CAR_SPACE* space, const CAR_SHOT* shot)
{
	VECTOR from, to, lookFrom, lookTo;
	VECTOR camera, look;
	int i, scale;
	int mirror;

	mirror = (shot->flags & SHOT_MIRROR) && CameraRandom(2) ? -1 : 1;

	GetShotPoint(space, &shot->from, mirror, &from);
	GetShotPoint(space, &shot->to, mirror, &to);
	GetShotPoint(space, &shot->lookFrom, mirror, &lookFrom);
	GetShotPoint(space, &shot->lookTo, mirror, &lookTo);

	// a bit nearer or farther every time
	scale = ONE * (92 + CameraRandom(17)) / 100;

	from.vx = lookFrom.vx + FIXEDH((from.vx - lookFrom.vx) * scale);
	from.vz = lookFrom.vz + FIXEDH((from.vz - lookFrom.vz) * scale);
	to.vx = lookTo.vx + FIXEDH((to.vx - lookTo.vx) * scale);
	to.vz = lookTo.vz + FIXEDH((to.vz - lookTo.vz) * scale);

	cam->lens = shot->lens;
	cam->roll = CameraRandom(2) ? shot->roll : -shot->roll;

	// half of the car in 130 pixels
	if (shot->flags & SHOT_FIT)
		cam->lens = MIN(cam->lens, MAX(256, 130 * ABS(from.vx) / space->length));

	// fieldOfView in config.ini
	cam->lens = cam->lens * gCameraDefaultScrZ / 256;

	CarToWorld(space, &from, &cam->from);
	CarToWorld(space, &to, &cam->to);
	CarToWorld(space, &lookFrom, &cam->lookFrom);
	CarToWorld(space, &lookTo, &cam->lookTo);

	if (!LiftCamera(&cam->from) || !LiftCamera(&cam->to))
		return 0;

	// start, middle and end
	for (i = 0; i < 3; i++)
	{
		BlendVec(&camera, &cam->from, &cam->to, CAR_CAMERA_STEPS * i / 2);
		BlendVec(&look, &cam->lookFrom, &cam->lookTo, CAR_CAMERA_STEPS * i / 2);

		if (!IsViewClear(space, &camera, &look))
			return 0;

		WorldToCar(space, &camera, &camera);
		WorldToCar(space, &look, &look);

		if (!KeepsIllusion(space, &camera, &look, cam->lens, cam->roll))
			return 0;
	}

	return 1;
}

// Collisions there depend on the position of the camera, see Havana3DOcclusion
static int IsInHavanaTunnel(int x, int z)
{
	return GameLevel == 1 && x <= -430044 && x >= -480278 && z <= -112814 && z >= -134323;
}

// Some other place in the city, as if the game was broken
static int SetupBugShot(CAR_CAMERA* cam, PLAYER* lp)
{
	VECTOR pos;
	int i;
	int angle, distance;

	if (NumPlayers > 1 || IsInHavanaTunnel(lp->pos[0], lp->pos[2]))
		return 0;

	for (i = 0; i < CAR_CAMERA_TRIES; i++)
	{
		angle = CameraRandom(4096);
		distance = 12000 + CameraRandom(28000);

		pos.vx = lp->pos[0] + FIXEDH(RSIN(angle) * distance);
		pos.vy = lp->pos[1];
		pos.vz = lp->pos[2] + FIXEDH(RCOS(angle) * distance);

		// only the nearest regions are loaded
		if (!valid_region(pos.vx, pos.vz) || IsInHavanaTunnel(pos.vx, pos.vz))
			continue;

		cam->from.vx = pos.vx;
		cam->from.vy = -MapHeight(&pos) - 60 - CameraRandom(1400);
		cam->from.vz = pos.vz;

		// away from the player
		angle += CameraRandom(2048) - 1024;

		cam->lookFrom.vx = pos.vx + FIXEDH(RSIN(angle) * 1000);
		cam->lookFrom.vy = cam->from.vy + CameraRandom(700) - 300;
		cam->lookFrom.vz = pos.vz + FIXEDH(RCOS(angle) * 1000);

		cam->to = cam->from;
		cam->lookTo = cam->lookFrom;
		cam->lens = gCameraDefaultScrZ;
		cam->roll = CameraRandom(200) - 100;

		return 1;
	}

	return 0;
}

// Call it after the original camera is set: it stays there if no other shot can be used
void StartCarCamera(int playerId, CAR_DATA* cp, LPPEDESTRIAN pPed)
{
	CAR_CAMERA* cam = &carCameras[playerId];
	CAR_SPACE space;
	int i, shot;

	cam->active = 0;
	cam->startCnt = CameraCnt;

	if (!gCinematicCarCamera)
		return;

	if (CameraRandom(CAR_CAMERA_BUG_CHANCE) == 0 && SetupBugShot(cam, &player[playerId]))
	{
		cam->active = 1;
		return;
	}

	if (!InitCarSpace(&space, cp, pPed))
		return;

	for (i = 0; i < CAR_CAMERA_TRIES; i++)
	{
		shot = CameraRandom(NUM_CAR_SHOTS + 1);

		if (shot == lastShot)
			continue;

		if (shot == SHOT_ORIGINAL)
			break;

		if (SetupShot(cam, &space, &carShots[shot]))
		{
			cam->active = 1;
			lastShot = shot;
			return;
		}
	}

	lastShot = SHOT_ORIGINAL;
}

// Returns 0 if the original camera must be used
int PlaceCarCamera(PLAYER* lp)
{
	CAR_CAMERA* cam = &carCameras[lp - player];
	VECTOR look;
	int t, d;

	if (!cam->active)
		return 0;

	t = CameraCnt - cam->startCnt;

	// other things can use the same type of camera
	if (NoPlayerControl || gInGameCutsceneActive || t < 0 || t > CAR_CAMERA_STEPS * 2)
	{
		cam->active = 0;
		return 0;
	}

	t = MIN(t, CAR_CAMERA_STEPS);

	BlendVec(&lp->cameraPos, &cam->from, &cam->to, t);
	BlendVec(&look, &cam->lookFrom, &cam->lookTo, t);

	d = PointAtTarget(&lp->cameraPos, &look, &camera_angle);
	camera_angle.vz = cam->roll & 0xfff;

	SetGeomScreen(scr_z = cam->lens);
	switch_detail_distance = 10000 + (d >> 1);
	BuildWorldMatrix();

	return 1;
}

#endif // FEAT_CINEMATIC_CAR_CAMERA
