#include "driver2.h"

#ifdef FEAT_FUEL

#include "fuel.h"
#include "system.h"
#include "mission.h"
#include "glaunch.h"
#include "cutscene.h"
#include "convert.h"
#include "players.h"
#include "cars.h"
#include "overlay.h"
#include "pad.h"
#ifdef FEAT_SPEEDOMETER
#include "speedometer.h"
#endif

// Levels go from 0 to ONE, so they don't depend on the capacity of the car
#define FUEL_LEVEL_FULL			ONE
#define FUEL_LEVEL_RESERVE		(ONE * 15 / 100)
#define FUEL_LEVEL_RANDOM_MIN	(ONE * 5 / 100)

// chance of finding a car in reserve, out of 256
#define FUEL_RESERVE_CHANCE		26

// What a usual car burns in one simulation step (30 per second).
// Idle + full speed + throttle is 1000
#define FUEL_BURN_IDLE			100
#define FUEL_BURN_FULL_SPEED	500
#define FUEL_BURN_THROTTLE		400
#define FUEL_BURN_WHEELSPIN		1200

// speed of a usual car at full throttle
#define FUEL_FULL_SPEED			200

// 8 minutes at full speed for a usual car
#define FUEL_USUAL_CAPACITY		(8 * 60 * 30 * (FUEL_BURN_IDLE + FUEL_BURN_FULL_SPEED + FUEL_BURN_THROTTLE))

// Volume of the collision box. Usual cars are 170-290, pickups 420, trucks and buses 550-2000
#define FUEL_USUAL_CAR_SIZE		240
#define FUEL_MIN_CAR_SIZE		100
#define FUEL_MAX_CAR_SIZE		800

// below this wheel speed the brake pedal would start the reverse gear
#define FUEL_BRAKE_WHEEL_SPEED	36864

#define FUEL_LAMP_RADIUS		5
#define FUEL_LAMP_SIDES			16

int gFuelConsumption = 0;
int gFuelActive = 0;

// level of the last car driven by the player. In-game cutscenes can replace the car with a copy
static int gLastFuelLevel = FUEL_LEVEL_FULL;

static PERCENTAGE_BAR FuelBar;

static int GetCarSize(CAR_DATA* cp)
{
	SVECTOR* box = &cp->ap.carCos->colBox;
	int size = (box->vx * box->vy >> 4) * box->vz >> 10;

	return MIN(MAX(size, FUEL_MIN_CAR_SIZE), FUEL_MAX_CAR_SIZE);
}

// Mass and power are the same for nearly all cars, so the size is used. ONE is a usual car
static int GetCapacityScale(CAR_DATA* cp)
{
	return ONE + (GetCarSize(cp) - FUEL_USUAL_CAR_SIZE) * 16;
}

static int GetBurnScale(CAR_DATA* cp)
{
	int scale = ONE + (GetCarSize(cp) - FUEL_USUAL_CAR_SIZE) * 12;
	int power = MIN(MAX(cp->ap.carCos->powerRatio, ONE / 2), ONE * 2);

	return FIXED(scale * power);
}

int GetFuelLevel(CAR_DATA* cp)
{
	if (cp->fuelCapacity == 0)
		return gLastFuelLevel;

	return MIN(cp->fuel / (cp->fuelCapacity / ONE), FUEL_LEVEL_FULL);
}

static void SetFuelLevel(CAR_DATA* cp, int level)
{
	cp->fuelCapacity = FUEL_USUAL_CAPACITY / ONE * GetCapacityScale(cp);
	cp->fuel = cp->fuelCapacity / ONE * level;

	gLastFuelLevel = level;
}

// called at the start of every game, restart and replay
void InitFuel(void)
{
	// replays use fuel only if it was used while recording, or they go out of sync
	if (NoPlayerControl == 0)
		gFuelActive = gFuelConsumption && NumPlayers == 1;

	gLastFuelLevel = FUEL_LEVEL_FULL;
}

void SetStartCarFuel(CAR_DATA* cp)
{
	int level = 0;

	if (!gFuelActive)
		return;

	// the mission continues from the previous one, with the same car
	if (gHaveStoredData && (MissionHeader->type & 1))
		level = MissionStartData.PlayerPos.fuel;

	if (level <= 0 || level > FUEL_LEVEL_FULL)
		level = FUEL_LEVEL_FULL;

	SetFuelLevel(cp, level);
}

void SetEnteredCarFuel(CAR_DATA* cp)
{
	int rnd, min, max;

	if (!gFuelActive)
		return;

	// the player was already in this car
	if (cp->fuelCapacity != 0)
	{
		gLastFuelLevel = GetFuelLevel(cp);
		return;
	}

	// depends only on the frame, so it's the same in replays
	rnd = Random2(0);

	if ((rnd & 255) < FUEL_RESERVE_CHANCE)
	{
		min = FUEL_LEVEL_RANDOM_MIN;
		max = FUEL_LEVEL_RESERVE;
	}
	else
	{
		min = FUEL_LEVEL_RESERVE;
		max = FUEL_LEVEL_FULL;
	}

	SetFuelLevel(cp, min + (max - min) * (rnd >> 8 & 255) / 255);
}

// 0 means that there is no level, as in old save games
int GetFuelLevelToSave(CAR_DATA* cp)
{
	if (!gFuelActive)
		return 0;

	return MAX(GetFuelLevel(cp), 1);
}

// Burns the fuel for one step. Returns the pad without the commands that need the engine if the tank is empty
u_int ProcessFuel(CAR_DATA* cp, u_int pad)
{
	int burn;

	if (!gFuelActive || cp->controlType != CONTROL_TYPE_PLAYER || gInGameCutsceneActive)
		return pad;

	if (cp->fuelCapacity == 0)
		SetFuelLevel(cp, gLastFuelLevel);

	if (cp->fuel > 0)
	{
		if ((pad & CAR_PAD_WHEELSPIN) && !(pad & CAR_PAD_HANDBRAKE))
		{
			burn = FUEL_BURN_WHEELSPIN;
		}
		else
		{
			burn = FUEL_BURN_IDLE + FUEL_BURN_FULL_SPEED * MIN(cp->hd.speed, FUEL_FULL_SPEED) / FUEL_FULL_SPEED;

			// the brake pedal is the throttle of the reverse gear
			if (pad & CAR_PAD_BRAKE)
			{
				if (cp->hd.wheel_speed <= 0)
					burn += FUEL_BURN_THROTTLE;
			}
			else if (pad & CAR_PAD_ACCEL)
			{
				burn += FUEL_BURN_THROTTLE;
			}
		}

		cp->fuel = MAX(cp->fuel - FIXED(burn * GetBurnScale(cp)), 0);
		gLastFuelLevel = GetFuelLevel(cp);
	}

	if (cp->fuel == 0)
	{
		pad &= ~(CAR_PAD_ACCEL | CAR_PAD_WHEELSPIN);

		// keep the car still instead of going in reverse
		if ((pad & CAR_PAD_BRAKE) && cp->hd.wheel_speed <= FUEL_BRAKE_WHEEL_SPEED)
		{
			pad &= ~CAR_PAD_BRAKE;
			pad |= CAR_PAD_HANDBRAKE;
		}
	}

	return pad;
}

void InitFuelBar(void)
{
	InitPercentageBar(&FuelBar, FUEL_LEVEL_FULL, NULL, NULL);

	// in line with the bottom of the minimap
	FuelBar.ypos = SCREEN_H - 15 - FuelBar.height;
	FuelBar.flags = 2;		// it has its own colours
	FuelBar.active = 1;
}

int IsFuelBarVisible(void)
{
	return gFuelActive && MainPlayer.playerType == PLAYER_TYPE_CAR && MainPlayer.playerCarId >= 0;
}

// from red to green, through yellow
static void GetFuelBarColour(int x, CVECTOR* colour)
{
	int value = x * 510 / FuelBar.width;

	colour->r = MIN(510 - value, 255);
	colour->g = MIN(value, 255);
	colour->b = 0;
}

static void DrawFuelBarPart(int startX, int endX)
{
	POLY_G4* poly;
	CVECTOR left, right;

	if (startX >= endX)
		return;

	GetFuelBarColour(startX, &left);
	GetFuelBarColour(endX, &right);

	poly = (POLY_G4*)current->primptr;
	setPolyG4(poly);

	setRGB0(poly, left.r, left.g, left.b);
	setRGB1(poly, right.r, right.g, right.b);
	setRGB2(poly, left.r / 4, left.g / 4, left.b / 4);
	setRGB3(poly, right.r / 4, right.g / 4, right.b / 4);

	setXY4(poly,
		FuelBar.xpos + startX, FuelBar.ypos,
		FuelBar.xpos + endX, FuelBar.ypos,
		FuelBar.xpos + startX, FuelBar.ypos + FuelBar.height,
		FuelBar.xpos + endX, FuelBar.ypos + FuelBar.height);

	addPrim(current->ot + 1, poly);
	current->primptr += sizeof(POLY_G4);
}

static void DrawFuelLampCircle(int x, int y, int radius, int r, int g, int b)
{
	POLY_F3* poly;
	int i, ang1, ang2;

	for (i = 0; i < FUEL_LAMP_SIDES; i++)
	{
		ang1 = i * 4096 / FUEL_LAMP_SIDES;
		ang2 = (i + 1) * 4096 / FUEL_LAMP_SIDES;

		poly = (POLY_F3*)current->primptr;
		setPolyF3(poly);
		setRGB0(poly, r, g, b);

		setXY3(poly,
			x, y,
			x + FIXEDH(RCOS(ang1) * radius), y + FIXEDH(RSIN(ang1) * radius),
			x + FIXEDH(RCOS(ang2) * radius), y + FIXEDH(RSIN(ang2) * radius));

		addPrim(current->ot + 1, poly);
		current->primptr += sizeof(POLY_F3);
	}
}

void DrawFuelBar(void)
{
	int level, fill, middle;
	int lampX, lampY;

	if (!IsFuelBarVisible())
		return;

#ifdef FEAT_SPEEDOMETER
	// the dial shows it
	if (gSpeedometer)
		return;
#endif

	level = GetFuelLevel(&car_data[MainPlayer.playerCarId]);

	FuelBar.xpos = gOverlayXPos;
	FuelBar.position = level;

	fill = FuelBar.width * level / FUEL_LEVEL_FULL;
	middle = FuelBar.width / 2;

	lampX = FuelBar.xpos + FuelBar.width + FUEL_LAMP_RADIUS + 5;
	lampY = FuelBar.ypos + FuelBar.height / 2;

	// what is added first is drawn over the rest
	if (level <= FUEL_LEVEL_RESERVE)
		DrawFuelLampCircle(lampX, lampY, FUEL_LAMP_RADIUS, 255, 160, 0);
	else
		DrawFuelLampCircle(lampX, lampY, FUEL_LAMP_RADIUS, 48, 30, 0);

	DrawFuelLampCircle(lampX, lampY, FUEL_LAMP_RADIUS + 1, 80, 80, 80);

	DrawFuelBarPart(0, MIN(fill, middle));
	DrawFuelBarPart(middle, fill);

	// background and border
	DrawPercentageBar(&FuelBar);
}

#endif // FEAT_FUEL
