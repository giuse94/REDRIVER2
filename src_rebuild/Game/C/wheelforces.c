#include "driver2.h"
#include "wheelforces.h"
#include "cars.h"
#include "main.h"
#include "gamesnd.h"
#include "debris.h"
#include "handling.h"
#include "cosmetic.h"
#include "dr2roads.h"
#include "mission.h"
#include "pad.h"
#include "sound.h"
#include "glaunch.h"
#include "system.h"
#include "cutscene.h"
#ifdef FEAT_REALISTIC_PHYSICS
#include "cutrecorder.h"
#endif

#define GRAVITY_FORCE		(-7456)			// D1 has -10922
#define BRAKE_LOCK_SPEED	41943			// the brake pedal can lock the wheels above this wheel speed

struct CAR_LOCALS
{
	LONGVECTOR4 vel;
	LONGVECTOR4 avel;
	int extraangulardamping;
	int aggressive;
#ifdef FEAT_REALISTIC_PHYSICS
	int realistic;
	int brakeUse;		// part of the grip used by the brakes, the wheels lock over ONE
#endif
};

HANDLING_TYPE handlingType[7] =
{
	// frictionScaleRatio, aggressiveBraking, fourWheelDrive, autoBrakeOn
	{ 32, 1, 0, 1 },
	{ 29, 0, 0, 0 },
	{ 45, 1, 1, 0 },
	{ 55, 1, 1, 0 },
	{ 68, 1, 1, 0 },
	{ 32, 1, 0, 1 },
	{ 29, 0, 0, 0 }
};

#ifdef FEAT_REALISTIC_PHYSICS
// full grip of a tyre, it's the limit of the original code
#define TYRE_MAX_GRIP			12500

// grip lost by a tyre which is completely sliding
#define TYRE_SLIDE_LOSS			(ONE / 4)

// compression of a spring when the car is still
#define WHEEL_REST_COMPRESSION	14

// how much the weight on a wheel changes its grip, ONE is a real tyre
#define WHEEL_LOAD_EFFECT		(ONE / 2)

// Steering angle of the keys at high speed, compared to the one with the most grip
#define STEER_LIMIT_MARGIN		(ONE * 5 / 4)
#define STEER_LIMIT_MIN			32

// Force of the brakes at the limit of the tyres, for each wheel. 65% is on the front
#define BRAKE_FRONT_FORCE		4100
#define BRAKE_REAR_FORCE		2200

// Force that the rear wheels can put on a dry road, for each wheel. Over it they spin
#define DRIVE_MAX_FORCE			8000
#define DRIVE_SPIN_GRIP			(ONE * 85 / 100)
#define DRIVE_SPIN_USE			(ONE * 80 / 100)	// it still has some grip for turning, or the car can't go straight on grass

// turning grip of the rear wheels when accelerating, before the part used by the engine
#define DRIVE_REAR_GRIP			1050

// Part of the turning grip which is lost when a tyre uses all of it to brake or accelerate
#define TYRE_SHARED_GRIP		65				// percent

// Resistance for each wheel: a part is constant, a part grows with the speed and the rest, of the air, with its square
#define ROLL_RESISTANCE			150
#define ROLL_RESISTANCE_GRASS	400
#define ORIGINAL_RESISTANCE		12				// grows with the speed
#define SPEED_RESISTANCE		4				// part of it which still does
#define ORIGINAL_TOP_SPEED		205

// friction coefficient of dry asphalt
#define DRY_FRICTION			(4050 + 500)

// Pressure builds up quickly until BRAKE_FAST_PRESSURE, then slowly, so there is time to release the pedal before the wheels lock
#define BRAKE_FAST_PRESSURE		(ONE * 3 / 4)
#define BRAKE_MAX_PRESSURE		(ONE * 5 / 4)
#define BRAKE_FAST_STEP			(ONE / 8)
#define BRAKE_SLOW_STEP			(ONE / 48)
#define BRAKE_RELEASE_STEP		(ONE / 6)

int gRealisticPhysics = 0;
int gRealisticPhysicsActive = 0;

// called at the start of every game, restart and replay
void InitRealisticPhysics(void)
{
	// recorded chases are always played with the original handling
	if (_CutRec_IsOn())
		gRealisticPhysicsActive = 0;
	// replays use the setting they were recorded with, or they go out of sync
	else if (NoPlayerControl == 0)
		gRealisticPhysicsActive = gRealisticPhysics;
}

static int IsRealisticCar(CAR_DATA* cp)
{
	// AI and cutscene cars need the original handling
	return gRealisticPhysicsActive && cp->controlType == CONTROL_TYPE_PLAYER;
}

// Differences between the cars, in percent. They are applied to the data of the original game
struct CAR_PROFILE
{
	short power;		// acceleration
	short topSpeed;
	short grip;
	short rearGrip;		// under 100 the rear slides before the front
	short brakes;
	short weight;		// in crashes
};

static const CAR_PROFILE defaultProfile = { 100, 100, 100, 100, 100, 100 };

// by city and car model, models from 5 to 7 don't exist
static const CAR_PROFILE carProfiles[4][13] =
{
	// Chicago
	{
		{ 108, 104, 104, 100, 108, 115 },	// police
		{ 106, 102, 100,  98, 100, 105 },	// sporty coupe
		{  94,  97,  96, 101,  94, 115 },	// big sedan
		{ 100, 100,  98, 100,  97, 110 },	// coupe
		{  88,  95,  94, 101,  90, 130 },	// van
		{ 0 }, { 0 }, { 0 },
		{  80, 100,  92, 104,  85, 400 },	// fire truck
		{  85,  95,  92, 104,  85, 250 },	// armoured van
		{  80, 100,  92, 104,  82, 300 },	// school bus
		{  75, 100,  90, 104,  80, 100 },	// truck, its weight is already infinite
		{ 110, 100, 102, 100, 102, 105 },	// muscle car
	},
	// Havana, old cars with weak brakes
	{
		{ 104, 100,  97, 100,  92, 110 },	// police
		{  97,  97,  93,  99,  86, 115 },	// coupe
		{  95,  95,  92, 100,  86, 115 },	// sedan
		{  97, 100,  93,  99,  86, 100 },	// small coupe
		{  90,  92,  90,  96,  84, 115 },	// pickup
		{ 0 }, { 0 }, { 0 },
		{  85, 100,  92, 103,  80, 200 },	// flatbed truck
		{  70,  80,  90, 104,  78, 230 },	// box truck
		{  80, 100,  92, 104,  80, 300 },	// bus
		{  62,  80,  94,  97,  85,  95 },	// camper van
		{  80,  84, 135, 106, 108,  50 },	// very small car, the original grip is too low
	},
	// Las Vegas
	{
		{ 108, 104, 104, 100, 108, 115 },	// police
		{ 112, 106, 101,  96, 102, 110 },	// muscle car
		{ 106, 103, 100,  98, 100, 110 },	// sporty coupe
		{  98,  99,  98, 100,  97, 115 },	// coupe
		{  92,  95,  94,  96,  94, 125 },	// pickup
		{ 0 }, { 0 }, { 0 },
		{  82,  92,  96, 104,  88, 170 },	// limousine
		{  82,  90,  93, 103,  90, 170 },	// ambulance
		{  70,  82,  90, 108,  82, 220 },	// box truck
		{ 104,  96,  95,  98,  96, 130 },	// off-road car
		{ 100, 102,  96,  98,  90, 105 },	// old coupe
	},
	// Rio, smaller and lighter cars
	{
		{ 104, 102, 106, 100, 108,  90 },	// police
		{ 108, 106, 107,  98, 106,  85 },	// sports car
		{  96,  97, 100, 101,  97,  85 },	// coupe
		{  96, 100, 101, 101,  97,  85 },	// small coupe
		{  94,  98,  95,  96,  94, 100 },	// pickup
		{ 0 }, { 0 }, { 0 },
		{  80, 100,  92, 104,  82, 190 },	// bus, already heavier than the others
		{  90,  90,  90,  96,  84, 115 },	// old pickup
		{  82, 100,  92, 104,  84, 250 },	// security truck
		{  82,  88,  96, 104,  88, 165 },	// limousine
		{  85, 100,  90,  97,  80, 300 },	// truck without trailer
	},
};

static const CAR_PROFILE* GetCarProfile(CAR_DATA* cp)
{
	const CAR_PROFILE* profile;
	int model;

	model = residentCarModels[cp->ap.model];

	// same as ProcessCosmeticsLump
	if (model == 13)
		model = MIN(MAX(10 - (residentCarModels[0] + residentCarModels[1] + residentCarModels[2]), 1), 4);

	if (GameLevel < 0 || GameLevel > 3 || model < 0 || model > 12)
		return &defaultProfile;

	profile = &carProfiles[GameLevel][model];

	return profile->power != 0 ? profile : &defaultProfile;
}

// Mass used when two cars collide, if one of them is a realistic one
int GetCollisionMass(CAR_DATA* cp, CAR_DATA* other)
{
	int mass;

	mass = cp->ap.carCos->mass;

	// 0x7fff is infinite
	if (mass == 0x7fff || (!IsRealisticCar(cp) && !IsRealisticCar(other)))
		return mass;

	return MIN(mass * GetCarProfile(cp)->weight / 100, 0x7ffe);
}

void UpdateBrakePressure(CAR_DATA* cp, u_int pad)
{
	int pressure;

	pressure = cp->brakePressure;

	// at low speed the pedal works as in the original game, it's also the reverse gear
	if (!IsRealisticCar(cp) || cp->hd.wheel_speed <= BRAKE_LOCK_SPEED)
		pressure = 0;
	else if (pad & CAR_PAD_BRAKE)
		pressure = MIN(pressure + (pressure < BRAKE_FAST_PRESSURE ? BRAKE_FAST_STEP : BRAKE_SLOW_STEP), BRAKE_MAX_PRESSURE);
	else if (pad & CAR_PAD_ACCEL)
		pressure = 0;
	else
		pressure = MAX(pressure - BRAKE_RELEASE_STEP, 0);

	cp->brakePressure = pressure;
}

// Scales the thrust by gear and engine revs. It's the original one at top speed
int GetGearThrust(CAR_DATA* cp, int thrust)
{
	static const int gearScale[4] = { ONE * 108 / 100, ONE * 105 / 100, ONE * 102 / 100, ONE };

	static const int torque[5][2] = {
		{ 0, ONE * 75 / 100 },
		{ 10000, ONE * 86 / 100 },
		{ 16000, ONE * 95 / 100 },
		{ 19680, ONE },			// top speed in the last gear
		{ 23500, ONE * 94 / 100 },
	};

	int revs, scale, i;

	if (!IsRealisticCar(cp))
		return thrust;

	revs = MIN(MAX(cp->hd.revs, 0), torque[4][0]);

	i = 1;
	while (revs > torque[i][0])
		i++;

	scale = torque[i - 1][1] + (torque[i][1] - torque[i - 1][1]) * (revs - torque[i - 1][0]) / (torque[i][0] - torque[i - 1][0]);

	thrust = thrust * GetCarProfile(cp)->power / 100;

	return FIXEDH(FIXEDH(thrust * scale) * gearScale[MIN(MAX(cp->hd.gear, 0), 3)]);
}

// The faster the car, the sooner its tyres slide
static int GetGripSpeedScale(int speed)
{
	int scale;

	scale = speed * 3 >> 1;

	if (scale < 32)
		scale = scale * -72 + 3696;
	else
		scale = 1424 - scale;

	return MIN(MAX(scale, 256), 3300);
}

// Keys can only steer fully, which is too much at high speed: the front tyres would just slide.
// Limits follow the direction of the movement, so it's still possible to countersteer
void GetSteerLimits(CAR_DATA* cp, int* left, int* right)
{
	int vx, vz, speed, frontX, frontZ, frontDist;
	int angle, margin, peak;

	if (!IsRealisticCar(cp) || cp->hd.wheel_speed <= BRAKE_LOCK_SPEED)
		return;

	// sideways speed where the tyres have the most grip, as part of the total speed
	peak = TYRE_MAX_GRIP * ONE / GetGripSpeedScale(cp->hd.speed);
	speed = cp->hd.speed * ONE;

	if (peak >= speed / 2)
		return;

	// speed of the front axle
	frontDist = cp->ap.carCos->wheelDisp[0].vz;
	frontX = FIXEDH(RSIN(cp->hd.direction) * frontDist);
	frontZ = FIXEDH(RCOS(cp->hd.direction) * frontDist);

	vx = cp->st.n.linearVelocity[0] + FIXEDH(cp->st.n.angularVelocity[1] * frontZ);
	vz = cp->st.n.linearVelocity[2] - FIXEDH(cp->st.n.angularVelocity[1] * frontX);

	angle = ((ratan2(vx >> 6, vz >> 6) - cp->hd.direction + 2048) & 4095) - 2048;

	// the car is going backwards
	if (ABS(angle) > 1024)
		return;

	// 652 is a radian
	margin = FIXEDH(peak * 10 / (speed / 652) * STEER_LIMIT_MARGIN) / 10;

	*right = MIN(MAX(angle + margin, STEER_LIMIT_MIN), *right);
	*left = MAX(MIN(angle - margin, -STEER_LIMIT_MIN), *left);
}

// Tyres grip more when there is more weight on them, but not in proportion
static int GetWheelLoadGrip(int compression)
{
	int load, grip;

	load = MIN(compression * ONE / WHEEL_REST_COMPRESSION, ONE * 2);
	grip = FIXEDH(load * (ONE * 13 - load * 3) / 10);

	return ONE + FIXEDH((grip - ONE) * WHEEL_LOAD_EFFECT);
}

static int GetSurfaceGrip(int onGrass)
{
	return ((onGrass ? 2048 : 4096) * (32400 - wetness) >> 15) + 500;
}

static void InitRealisticForces(CAR_DATA* cp, CAR_LOCALS* cl)
{
	int i, grip;

	cl->realistic = IsRealisticCar(cp);
	cl->brakeUse = 0;

	if (!cl->realistic || cp->brakePressure == 0 || cp->hd.wheel_speed <= BRAKE_LOCK_SPEED)
		return;

	grip = 0;
	for (i = 0; i < 4; i++)
		grip += GetSurfaceGrip(cp->hd.wheel[i].onGrass);

	// wheels lock earlier on wet roads and grass
	cl->brakeUse = cp->brakePressure * (DRY_FRICTION * 4) / grip;
}

// Turning grip which is left to a tyre when part of its grip is used to brake or accelerate
static int GetTurnGrip(int used)
{
	return ONE - FIXEDH(used * used) * TYRE_SHARED_GRIP / 100;
}

// The engine slows the car when the throttle is released, more in low gears
static int GetEngineBrake(CAR_DATA* cp)
{
	static const int gearBrake[4] = { 300, 240, 180, 140 };

	return gearBrake[MIN(MAX(cp->hd.gear, 0), 3)] * MIN(MAX(cp->hd.revs, 0), 20000) / 20000;
}

// Replaces ORIGINAL_RESISTANCE, in 1/16. At the top speed of the car it's the same as the engine force
static int GetResistance(CAR_DATA* cp, int friction, int onGrass)
{
	const CAR_PROFILE* profile;
	int speed, topSpeed, topForce, topAirForce, roll, force;

	profile = GetCarProfile(cp);

	speed = MAX(cp->hd.speed, 1);
	topSpeed = MAX(ORIGINAL_TOP_SPEED * cp->ap.carCos->powerRatio / ONE, 50);
	topForce = topSpeed * ORIGINAL_RESISTANCE * profile->power / 100;
	topSpeed = topSpeed * profile->topSpeed / 100;
	topAirForce = topForce - topSpeed * SPEED_RESISTANCE - ROLL_RESISTANCE;

	roll = onGrass ? ROLL_RESISTANCE_GRASS : ROLL_RESISTANCE;
	force = roll + speed * SPEED_RESISTANCE + topAirForce * speed / topSpeed * speed / topSpeed;

	// forces are multiplied by the friction of the road, but it doesn't change the resistance
	return MIN(force * 16 / speed, ORIGINAL_RESISTANCE * 16 * 2) * DRY_FRICTION / friction;
}

// Real tyres have the most grip just before they start to slide
static int GetSlidingGrip(int grip, int slidevel, int speedScale)
{
	int peak, excess;

	peak = TYRE_MAX_GRIP * ONE / MAX(speedScale, 256);
	excess = MIN(ABS(slidevel) - peak, peak * 2);

	if (excess <= 0)
		return grip;

	return FIXEDH(grip * (ONE - excess / 2 * TYRE_SLIDE_LOSS / peak));
}

// damage goes from 0 to 4095 for each side. Over 2000 there is smoke
#define DAMAGE_PULL_START		500
#define DAMAGE_PULL_MAX			600				// sideways force on each front wheel
#define DAMAGE_POWER_START		2000
#define DAMAGE_POWER_LOSS		(ONE * 30 / 100)

// The engine loses power when the front of the car is badly damaged
int GetDamagedThrust(CAR_DATA* cp, int thrust)
{
	int damage;

	if (!IsRealisticCar(cp))
		return thrust;

	damage = MAX(cp->ap.damage[0], cp->ap.damage[1]) - DAMAGE_POWER_START;

	if (damage <= 0)
		return thrust;

	return FIXEDH(thrust * (ONE - DAMAGE_POWER_LOSS * damage / (4095 - DAMAGE_POWER_START)));
}

// The car pulls to the front side which has more damage. It's a force since the steering code ignores angles under 1 degree
static int GetDamagePull(CAR_DATA* cp)
{
	int difference, pull, speed;

	if (!IsRealisticCar(cp))
		return 0;

	difference = cp->ap.damage[1] - cp->ap.damage[0];
	pull = MIN(MAX(ABS(difference) - DAMAGE_PULL_START, 0) * 2 / 5, DAMAGE_PULL_MAX);

	// not when the car is still or in reverse
	speed = MIN(MAX(cp->hd.wheel_speed >> 12, 0), 64);
	pull = pull * speed / 64;

	return difference < 0 ? -pull : pull;
}
#endif

// [D] [T]
void StepCars(void)
{
	CAR_DATA** ppCar;
	CAR_DATA** end;

	ppCar = active_car_list;
	end = active_car_list + num_active_cars;

	// step active cars
	while (ppCar < end)
	{
		StepOneCar(*ppCar);
		ControlCarRevs(*ppCar++);
	}
}

// [D] [T]
void GetFrictionScalesDriver1(CAR_DATA* cp, CAR_LOCALS* cl, int* frontFS, int* rearFS)
{
	int autoBrake;
	int q;
	int canLock;
	_HANDLING_TYPE* hp;

	hp = &handlingType[cp->hndType];
	canLock = 1;

	if (cp->thrust < 0)
		*frontFS = 1453;
	else if (cp->thrust < 1)
		*frontFS = 937;
	else
		*frontFS = 820;

#ifdef FEAT_REALISTIC_PHYSICS
	// brakes still work with the wheels rolling
	if (cl->realistic && cl->brakeUse <= ONE && cp->hd.wheel_speed > BRAKE_LOCK_SPEED)
	{
		canLock = 0;

		if (cp->thrust < 0)
			*frontFS = 1050;
	}

	// the original code takes grip from the front when accelerating, here the weight already does it
	if (cl->realistic && cp->thrust > 0)
		*frontFS = 1000;
#endif

	autoBrake = cp->hd.autoBrake;

#ifdef FEAT_REALISTIC_PHYSICS
	// it's a steering help which moves grip to the front wheels
	if (cl->realistic)
		autoBrake = 0;
#endif

	if (cp->wheelspin == 0 && hp->autoBrakeOn != 0 && autoBrake > 0 && cp->hd.wheel_speed > 0)
	{
		q = autoBrake << 1;

		if (autoBrake > 13)
		{
			autoBrake = 13;
			q = 26;
		}

		*frontFS += (q + autoBrake) * 15;

		D_CHECK_ERROR(hp->autoBrakeOn == 2, "invalid autoBrakeOn");
	}

	if ((cp->thrust < 0 && cp->hd.wheel_speed > BRAKE_LOCK_SPEED && cp->hndType == 0 && canLock) ||
		(cp->controlType == CONTROL_TYPE_CIV_AI && cp->ai.c.thrustState == CIV_AI_THRUST_STOP && cp->ai.c.ctrlState != CIV_AI_CTRL_DIED_WITH_MUSIC))
	{
		cp->hd.wheel[3].locked = 1;
		cp->hd.wheel[2].locked = 1;
		cp->hd.wheel[1].locked = 1;
		cp->hd.wheel[0].locked = 1;
	}
	else
	{
		cp->hd.wheel[3].locked = 0;
		cp->hd.wheel[2].locked = 0;
		cp->hd.wheel[1].locked = 0;
		cp->hd.wheel[0].locked = 0;
	}

	if (cp->handbrake == 0)
	{
		if (cp->wheelspin != 0)
			*frontFS += 600;
	}
	else
	{
		if (cp->thrust > -1)
			cp->thrust = 0;

		if (cp->hd.wheel_speed < 1)
			*frontFS -= 375;
		else
			*frontFS += 656;

		cp->hd.wheel[1].locked = 1;
		cp->hd.wheel[3].locked = 1;
		cp->wheelspin = 0;
	}

	if (cp->hd.wheel_speed < 0 && cp->thrust > -1 && cp->handbrake == 0)
	{
		*frontFS -= 400;
	}

	*rearFS = 0x780 - *frontFS;

#ifdef FEAT_REALISTIC_PHYSICS
	if (cl->realistic && cp->thrust > 0 && cp->wheelspin == 0)
		*rearFS = DRIVE_REAR_GRIP;
#endif

	if (cp->wheelspin != 0)
	{
		cp->thrust = FIXEDH(cp->ap.carCos->powerRatio * 5000);
	}

	if (cp->thrust < 0 && cp->hd.wheel_speed > BRAKE_LOCK_SPEED && cl->aggressive != 0 && canLock)
	{
		*frontFS = (*frontFS * 10) / 8;
		*rearFS = (*rearFS * 10) / 8;
	}
	else
	{
		int moreFrontGrip = cp->hd.wheel[0].onGrass;

#ifdef FEAT_REALISTIC_PHYSICS
		// it makes the rear slide too easily
		if (cl->realistic)
			moreFrontGrip = 0;
#endif

		if (moreFrontGrip == 0)
			*frontFS = (*frontFS * 36 - *frontFS) / 32;
		else
			*frontFS = (*frontFS * 40 - *frontFS) / 32;
	}

	*frontFS = (*frontFS * hp->frictionScaleRatio) / 32;
	*rearFS = (*rearFS * hp->frictionScaleRatio) / 32;

	if ((cp->hndType == 5) && (cp->ai.l.dstate == 5))
	{
		*frontFS = (*frontFS * 3) / 2;
		*rearFS = (*rearFS * 3) / 2;
	}

	int traction = cp->ap.carCos->traction;

	if (traction != 4096)
	{
		*frontFS = FIXEDH(*frontFS * traction);
		*rearFS = FIXEDH(*rearFS * traction);
	}

#ifdef FEAT_REALISTIC_PHYSICS
	if (cl->realistic)
	{
		const CAR_PROFILE* profile = GetCarProfile(cp);

		*frontFS = *frontFS * profile->grip / 100;
		*rearFS = *rearFS * profile->grip / 100 * profile->rearGrip / 100;
	}

	// the grip used by the brakes can't be used for turning
	if (cl->brakeUse > 0 && cp->hd.wheel[0].locked == 0)
	{
		int brakeUse = MIN(cl->brakeUse, ONE);
		int turnGrip = GetTurnGrip(brakeUse);

		*frontFS = FIXEDH(*frontFS * turnGrip);
		*rearFS = FIXEDH(*rearFS * turnGrip);
	}
#endif
}

// [D] [T]
void ConvertTorqueToAngularAcceleration(CAR_DATA* cp, CAR_LOCALS* cl)
{
	int twistY, twistZ;
	int zd;
	int i;

	twistY = car_cosmetics[cp->ap.model].twistRateY;
	twistZ = car_cosmetics[cp->ap.model].twistRateZ;

	zd = (twistZ - twistY) * FIXEDH(cp->hd.where.m[0][2] * cp->hd.aacc[0] + cp->hd.where.m[1][2] * cp->hd.aacc[1] + cp->hd.where.m[2][2] * cp->hd.aacc[2]);

	for (i = 0; i < 3; i++)
	{
		cp->hd.aacc[i] = cp->hd.aacc[i] * twistY + FIXEDH(cp->hd.where.m[i][2] * zd - cl->avel[i] * 128);

		if (cl->extraangulardamping == 1)
			cp->hd.aacc[i] -= cl->avel[i] / 8;
	}
}


// [D] [T]
void AddWheelForcesDriver1(CAR_DATA* cp, CAR_LOCALS* cl)
{
	int oldCompression, newCompression;
	int dir;
	int forcefac;
	int angle;
	int lfx, lfz;
	int sidevel, slidevel;
	int susForce;
	int chan;
	WHEEL* wheel;
	int friction_coef;
	int oldSpeed, wheelspd;
	LONGVECTOR4 wheelPos, surfacePoint, surfaceNormal;
	VECTOR force;
	LONGVECTOR4 pointVel;
	int frontFS, rearFS;
	sdPlane* SurfacePtr;
	int i;
	int cdx, cdz;
	int sdx, sdz;
	CAR_COSMETICS* car_cos;
	int player_id;
	int oldCutRoughness;
	int rearThrust, driveForce;
#ifdef FEAT_REALISTIC_PHYSICS
	int frontBrake, rearBrake, realSlidevel, loadGrip, damagePull;
	int roadFriction;
#endif

	oldSpeed = cp->hd.speed * 3 >> 1;

	if (oldSpeed < 32)
		oldSpeed = oldSpeed * -72 + 3696;
	else
		oldSpeed = 1424 - oldSpeed;

	dir = cp->hd.direction;
	cdx = RSIN(dir);
	cdz = RCOS(dir);

	dir += cp->wheel_angle;
	sdx = RSIN(dir);
	sdz = RCOS(dir);

	player_id = GetPlayerId(cp);
	car_cos = &car_cosmetics[cp->ap.model];
	oldCutRoughness = gInGameCutsceneActive && gCurrentMissionNumber == 23 && gInGameCutsceneID == 0; // [A] hack moved here

#ifdef FEAT_REALISTIC_PHYSICS
	InitRealisticForces(cp, cl);
#endif
	GetFrictionScalesDriver1(cp, cl, &frontFS, &rearFS);

	rearThrust = cp->thrust;
#ifdef FEAT_REALISTIC_PHYSICS
	damagePull = GetDamagePull(cp);
	frontBrake = 0;
	rearBrake = 0;
	loadGrip = ONE;

	if (cl->realistic && cp->hd.wheel_speed > BRAKE_LOCK_SPEED)
	{
		int brakeUse = MIN(cl->brakeUse, ONE) * GetCarProfile(cp)->brakes / 100;

		frontBrake = FIXEDH(BRAKE_FRONT_FORCE * brakeUse);
		rearBrake = FIXEDH(BRAKE_REAR_FORCE * brakeUse);
		rearThrust = MAX(rearThrust, 0);
	}
#endif

	cp->hd.front_vel = 0;
	cp->hd.rear_vel = 0;

	if (oldSpeed > 3300)
		oldSpeed = 3300;

	i = 3;
	wheel = cp->hd.wheel + 3;
	do {
		gte_ldv0(&car_cos->wheelDisp[i]);

		gte_rtv0tr();
		gte_stlvnl(wheelPos);

		FindSurfaceD2((VECTOR*)&wheelPos, (VECTOR*)&surfaceNormal, (VECTOR*)&surfacePoint, &SurfacePtr);

		if (SurfacePtr && SurfacePtr->surface == SURF_GRASS)
		{
			int roughness;
			roughness = RSIN((surfacePoint[0] + surfacePoint[2]) * 2) >> 8;

			surfacePoint[1] += oldCutRoughness ? (roughness >> 1) : (roughness / 3);

			forcefac = 2048;
		}
		else
		{
			forcefac = 4096;
		}

		friction_coef = (forcefac * (32400 - wetness) >> 15) + 500;
#ifdef FEAT_REALISTIC_PHYSICS
		roadFriction = friction_coef;
#endif

		if (SurfacePtr != NULL)
			wheel->onGrass = SurfacePtr->surface == SURF_GRASS;
		else
			wheel->onGrass = 0;

		if (SurfacePtr)
		{
			switch (SurfacePtr->surface)
			{
				case SURF_GRASS:
				case SURF_WATER:
				case SURF_DEEPWATER:
				case SURF_SAND:
					wheel->surface = 0x80;
					break;
				default:
					wheel->surface = 0;
			}

			// [A] indication of Event surface which means we can't add tyre tracks for that wheel
			if (SurfacePtr->surface - 16U < 16)
				wheel->surface |= 0x8;

			switch (SurfacePtr->surface)
			{
				case SURF_ALLEY:
					wheel->surface |= 0x2;
					break;
				case SURF_WATER:
				case SURF_DEEPWATER:
					wheel->surface |= 0x1;
					break;
				case SURF_SAND:
					wheel->surface |= 0x3;
					break;
			}
		}
		else
		{
			wheel->surface = 0;
		}

		oldCompression = wheel->susCompression;
		newCompression = FIXEDH((surfacePoint[1] - wheelPos[1]) * surfaceNormal[1]) + 14;

		if (newCompression < 0)
			newCompression = 0;

		if (newCompression > 800)
			newCompression = 12;

		// play wheel collision sound
		// and apply vibration to player controller
		if (cp->controlType == CONTROL_TYPE_PLAYER)
		{
			if (ABS(newCompression - oldCompression) > 12 && (i & 1U) != 0)
			{
				chan = GetFreeChannel(0);
				if(chan > -1)
				{
					if (NumPlayers > 1 && NoPlayerControl == 0)
						SetPlayerOwnsChannel(chan, player_id);

					Start3DSoundVolPitch(chan, SOUND_BANK_SFX, 1, cp->hd.where.t[0], cp->hd.where.t[1], cp->hd.where.t[2], -2500, 400);
					SetChannelPosition3(chan, (VECTOR*)cp->hd.where.t, NULL, -2500, 400, 0);
				}
			}

			if (newCompression >= 65)
				SetPadVibration(*cp->ai.padid, 1);
			else if (newCompression >= 35)
				SetPadVibration(*cp->ai.padid, 2);
			else if (newCompression > 25)
				SetPadVibration(*cp->ai.padid, 3);
		}

		if (newCompression > 42)
			newCompression = 42;

		if (newCompression == 0 && oldCompression == 0)
		{
			wheel->susCompression = 0;
		}
		else
		{
			wheelPos[2] = wheelPos[2] - cp->hd.where.t[2];
			wheelPos[1] = wheelPos[1] - cp->hd.where.t[1];
			wheelPos[0] = wheelPos[0] - cp->hd.where.t[0];

			force.vz = 0;
			force.vx = 0;

			pointVel[0] = FIXEDH(cl->avel[1] * wheelPos[2] - cl->avel[2] * wheelPos[1]) + cl->vel[0];
			pointVel[2] = FIXEDH(cl->avel[0] * wheelPos[1] - cl->avel[1] * wheelPos[0]) + cl->vel[2];

			// that's our spring
			susForce = newCompression * 230 - oldCompression * 100;

			if (wheel->locked)
			{
				dir = ratan2(pointVel[0] >> 6, pointVel[2] >> 6);

				lfx = RSIN(dir);
				lfz = RCOS(dir);

				if (ABS(pointVel[0]) + ABS(pointVel[2]) < 8000)
				{
					surfaceNormal[0] = 0;
					surfaceNormal[1] = ONE;
					surfaceNormal[2] = 0;
				}
			}
			else
			{
				if (i & 1)
				{
					lfz = -cdx;
					lfx = cdz;
				}
				else
				{
					lfz = -sdx;
					lfx = sdz;
				}
			}

			slidevel = (pointVel[0] / 64) * (lfx / 64) + (pointVel[2] / 64) * (lfz / 64);
#ifdef FEAT_REALISTIC_PHYSICS

			// the original code ignores angles under 1 degree
			if (cl->realistic)
				slidevel = ((long long)pointVel[0] * lfx + (long long)pointVel[2] * lfz) >> 12;
#endif
			wheelspd = ABS((oldSpeed / 64) * (slidevel / 64));
#ifdef FEAT_REALISTIC_PHYSICS
			realSlidevel = slidevel;
#endif

			if (slidevel > 50000)
			{
				slidevel = 12500;
			}
			else if (slidevel < -50000)
			{
				slidevel = -12500;
			}
			else
			{
				slidevel = FIXEDH(oldSpeed * slidevel);

				if (slidevel > 12500)
					slidevel = 12500;

				if (slidevel < -12500)
					slidevel = -12500;
			}

#ifdef FEAT_REALISTIC_PHYSICS
			if (cl->realistic)
			{
				loadGrip = GetWheelLoadGrip(newCompression + oldCompression >> 1);
				slidevel = FIXEDH(GetSlidingGrip(slidevel, realSlidevel, oldSpeed) * loadGrip);
			}
#endif

			if ((i & 1U) != 0)
			{
				// rear wheels
				if (wheel->locked == 0)
				{
					sidevel = FIXEDH(rearFS * slidevel);
					driveForce = rearThrust;

#ifdef FEAT_REALISTIC_PHYSICS
					// the brake pedal and the burnout button work as in the original game
					if (cl->realistic && cp->thrust >= 0 && cp->wheelspin == 0)
					{
						int maxForce, maxSide, used;

						// engine force doesn't depend on the road, just the grip does
						driveForce = driveForce * DRY_FRICTION / roadFriction;
						maxForce = FIXEDH(DRIVE_MAX_FORCE * loadGrip) * GetCarProfile(cp)->grip / 100;

						if (driveForce > maxForce)
						{
							used = DRIVE_SPIN_USE;
							driveForce = FIXEDH(maxForce * DRIVE_SPIN_GRIP);

							// for the skid marks and sound
							cp->hd.rear_vel = MAX(cp->hd.rear_vel, 16000);
						}
						else
						{
							used = MIN(driveForce * ONE / maxForce, DRIVE_SPIN_USE);
						}

						// just the limit is lower, small corrections still work
						maxSide = FIXEDH(rearFS * FIXEDH(FIXEDH(TYRE_MAX_GRIP * loadGrip) * GetTurnGrip(used)));
						sidevel = MIN(MAX(sidevel, -maxSide), maxSide);

						if (cp->thrust == 0 && cp->hd.wheel_speed > 0)
							driveForce -= GetEngineBrake(cp) * DRY_FRICTION / roadFriction;
					}
#endif

					if (handlingType[cp->hndType].autoBrakeOn != 0 && 0 < sidevel * cp->wheel_angle)
						cp->hd.autoBrake = -1;

					force.vx = -lfz * driveForce;
					force.vz = lfx * driveForce;
#ifdef FEAT_REALISTIC_PHYSICS

					if (rearBrake != 0)
					{
						force.vx += lfz * FIXEDH(rearBrake * loadGrip);
						force.vz -= lfx * FIXEDH(rearBrake * loadGrip);
					}
#endif
				}
				else
				{
					sidevel = FixHalfRound(frontFS * slidevel, 14);
				}

				if (cp->hd.rear_vel < wheelspd)
					cp->hd.rear_vel = wheelspd;
			}
			else
			{
				// front wheels
				sidevel = frontFS * slidevel + 2048 >> 12;
#ifdef FEAT_REALISTIC_PHYSICS
				if (wheel->locked == 0)
					sidevel -= damagePull;
#endif
				
				if (wheel->locked)
				{
					sidevel = (frontFS * slidevel + 2048 >> 13) + sidevel >> 1;
					
					forcefac = FixHalfRound(FIXEDH(-sidevel * lfx) * sdz - FIXEDH(-sidevel * lfz) * sdx, 11);
					
					force.vx = forcefac * sdz;
					force.vz = -forcefac * sdx;
				}
				else
				{
					if (cp->controlType == CONTROL_TYPE_PURSUER_AI)
					{
						force.vx = sdx * cp->thrust;
						force.vz = sdz * cp->thrust;
					}
#ifdef FEAT_REALISTIC_PHYSICS
					else if (frontBrake != 0)
					{
						force.vx = -sdx * FIXEDH(frontBrake * loadGrip);
						force.vz = -sdz * FIXEDH(frontBrake * loadGrip);
					}
#endif
				}

				if (cp->hd.front_vel < wheelspd)
					cp->hd.front_vel = wheelspd;

			}

			force.vx += (susForce * surfaceNormal[0] - sidevel * lfx) - cl->vel[0] * 12;
			force.vz += (susForce * surfaceNormal[2] - sidevel * lfz) - cl->vel[2] * 12;

#ifdef FEAT_REALISTIC_PHYSICS
			if (cl->realistic)
			{
				int resistance = GetResistance(cp, roadFriction, wheel->onGrass) - ORIGINAL_RESISTANCE * 16;

				force.vx -= (cl->vel[0] >> 4) * resistance;
				force.vz -= (cl->vel[2] >> 4) * resistance;
			}
#endif

			// apply speed reduction by water
			if ((wheel->surface & 7) == 1)
			{
				force.vx -= cl->vel[0] * 75;
				force.vz -= cl->vel[2] * 75;
			}

			angle = cp->hd.where.m[1][1];

			if (angle < 2048)
			{
				angle = 4096 - angle;

				if (angle <= 4096)
					angle = 4096 - FIXEDH(angle * angle);
				else
					angle = 0;

				friction_coef = FIXEDH(friction_coef * angle);
			}

			if (surfaceNormal[1] < 3276)
				friction_coef = friction_coef * surfaceNormal[1] * 5 >> 0xe;

			force.vy = FIXEDH(susForce * surfaceNormal[1] - cl->vel[1] * 12);
			force.vx = FIXEDH(force.vx) * friction_coef >> 0xc;
			force.vz = FIXEDH(force.vz) * friction_coef >> 0xc;

			// pursuer cars have more stability
			if (cp->controlType == CONTROL_TYPE_PURSUER_AI)
			{
				if (gCopDifficultyLevel == 2)
					wheelPos[1] = (wheelPos[1] * 12) / 32;
				else
					wheelPos[1] = (wheelPos[1] * 19) / 32;
			}

			cp->hd.acc[0] += force.vx;
			cp->hd.acc[1] += force.vy;
			cp->hd.acc[2] += force.vz;
	
			cp->hd.aacc[0] += FIXEDH(wheelPos[1] * force.vz - wheelPos[2] * force.vy);
			cp->hd.aacc[1] += FIXEDH(wheelPos[2] * force.vx - wheelPos[0] * force.vz);
			cp->hd.aacc[2] += FIXEDH(wheelPos[0] * force.vy - wheelPos[1] * force.vx);

			wheel->susCompression = newCompression;
		}
		wheel--;
		i--;
	} while (i >= 0);

	if (cp->hd.wheel[1].susCompression == 0 && cp->hd.wheel[3].susCompression == 0)
	{
		if (cp->thrust >= 1)
			cp->hd.wheel_speed = 1703936 + 0x4000;
		else if (cp->thrust <= -1)
			cp->hd.wheel_speed = -1245184 + 0x4000;
		else
			cp->hd.wheel_speed = 0;
	}
	else
	{
		cp->hd.wheel_speed = cdz / 64 * (cl->vel[2] / 64) + cdx / 64 * (cl->vel[0] / 64);
	}
}

// [D] [T]
void StepOneCar(CAR_DATA* cp)
{
	static int frictionLimit[6] = {
		1005 * ONE, 6030 * ONE,
		1005 * ONE, 5025 * ONE,
		1884 * ONE, 5025 * ONE
	};

	volatile int impulse;
	CAR_COSMETICS* car_cos;
	int friToUse;
	int lift;
	int a, b, speed;
	int count, i;
	CAR_LOCALS _cl;
	LONGVECTOR4 deepestNormal, deepestLever, deepestPoint;
	LONGVECTOR4 pointPos, surfacePoint, surfaceNormal;
	LONGVECTOR4 lever, reaction;
	VECTOR direction;
	sdPlane* SurfacePtr;

	if (cp->controlType == CONTROL_TYPE_NONE)
		return;

	SurfacePtr = NULL;
	_cl.aggressive = handlingType[cp->hndType].aggressiveBraking;
	_cl.extraangulardamping = 0;

	for (i = 0; i < 3; i++)
	{
		_cl.vel[i] = cp->st.n.linearVelocity[i];
		_cl.avel[i] = cp->st.n.angularVelocity[i];
		
		cp->st.n.fposition[i] = (cp->st.n.fposition[i] & 0xF) + cp->hd.where.t[i] * 16;
	}

	cp->hd.acc[0] = 0;
	cp->hd.acc[1] = GRAVITY_FORCE; // apply gravity
	cp->hd.acc[2] = 0;

	// calculate car speed
	a = ABS(FIXEDH(_cl.vel[0]));
	b = ABS(FIXEDH(_cl.vel[2]));

	if (a < b)
		speed = b + a / 2;
	else
		speed = a + b / 2;

	cp->hd.speed = speed;

	car_cos = cp->ap.carCos;
	lift = 0;

	gte_SetRotMatrix(&cp->hd.where);
	gte_SetTransMatrix(&cp->hd.where);

	count = 12;

	if (cp->hd.where.m[1][1] > 2048)
	{
		if(cp->controlType == CONTROL_TYPE_CIV_AI)
			count = (cp->totalDamage != 0) * 4;
		else
			count = 4;
	}

	count--;

	// calculate lifting factor
	while (count >= 0)
	{
		gte_ldv0(&car_cos->cPoints[count]);

		gte_rtv0tr();

		gte_stlvnl(pointPos);

		lever[0] = pointPos[0] - cp->hd.where.t[0];
		lever[1] = pointPos[1] - cp->hd.where.t[1];
		lever[2] = pointPos[2] - cp->hd.where.t[2];

		FindSurfaceD2((VECTOR*)pointPos, (VECTOR*)surfaceNormal, (VECTOR*)&surfacePoint, &SurfacePtr);

		if (SurfacePtr && SurfacePtr->surface == SURF_GRASS)
		{
			surfacePoint[1] += (RSIN((surfacePoint[0] + surfacePoint[2]) * 2) >> 8) / 3;
		}

		if ((surfacePoint[1] - pointPos[1]) - 1U < 799)
		{
			int newLift;

			newLift = FIXEDH((surfacePoint[1] - pointPos[1]) * surfaceNormal[1]);

			if (lift < newLift)
			{
				friToUse = 0;

				deepestNormal[0] = surfaceNormal[0];
				deepestNormal[1] = surfaceNormal[1];
				deepestNormal[2] = surfaceNormal[2];

				deepestLever[0] = lever[0];
				deepestLever[1] = lever[1];
				deepestLever[2] = lever[2];

				deepestPoint[0] = surfacePoint[0];
				deepestPoint[1] = surfacePoint[1];
				deepestPoint[2] = surfacePoint[2];

				lift = newLift;

				if (count > 3)
					friToUse = 3;
			}
		}

		count--;
	}

	// do lifting
	if (lift != 0)
	{
		int strikeVel;
		int componant;

		int lever_dot_n;
		int twistY;
		int displacementsquared;

		lever[0] = FIXEDH(_cl.avel[1] * deepestLever[2] - _cl.avel[2] * deepestLever[1]) + _cl.vel[0];
		lever[1] = FIXEDH(_cl.avel[2] * deepestLever[0] - _cl.avel[0] * deepestLever[2]) + _cl.vel[1];
		lever[2] = FIXEDH(_cl.avel[0] * deepestLever[1] - _cl.avel[1] * deepestLever[0]) + _cl.vel[2];

		twistY = car_cos->twistRateY;

		lever_dot_n = FIXEDH(deepestLever[0] * deepestNormal[0] + deepestLever[1] * deepestNormal[1] + deepestLever[2] * deepestNormal[2]);
		displacementsquared = FIXEDH(((deepestLever[0] * deepestLever[0] + deepestLever[1] * deepestLever[1] + deepestLever[2] * deepestLever[2]) - lever_dot_n * lever_dot_n) * twistY) + 4096;

		strikeVel = (lever[0] >> 6) * (deepestNormal[0] >> 6) + (lever[1] >> 6) * (deepestNormal[1] >> 6) + (lever[2] >> 6) * (deepestNormal[2] >> 6);
		impulse = (strikeVel / displacementsquared) * -2048;

		// apply friction
		componant = 2;
		do {
			int loss;
			int limit;

			limit = frictionLimit[friToUse + 2 - componant];
			loss = lever[componant] * 67;

			if (loss <= limit)
			{
				if (loss < -limit)
					limit = -limit;
				else
					limit = loss;
			}

			reaction[componant] = FIXEDH(impulse * deepestNormal[componant] - limit);
			componant--;
		} while (componant >= 0);

		if (impulse > 20000)
		{
			if (gNight == 1)
			{
				direction.vx = 0;
				direction.vy = 50;
				direction.vz = 0;

				Setup_Sparks((VECTOR*)&deepestPoint, &direction, 15, 1);
			}
			else
			{
				direction.vx = 0;
				direction.vy = 40;
				direction.vz = 0;

				Setup_Debris((VECTOR*)&deepestPoint, &direction, 10, 0);
			}

			if (SurfacePtr && (SurfacePtr->surface != SURF_DEEPWATER) && (SurfacePtr->surface != SURF_WATER))
			{
				CollisionSound(GetPlayerId(cp), cp, (impulse / 6 + (impulse >> 0x1f) >> 3) - (impulse >> 0x1f), 0);
			}
		}

		cp->hd.acc[0] += reaction[0];
		cp->hd.acc[1] += reaction[1];
		cp->hd.acc[2] += reaction[2];

		cp->hd.aacc[0] += FIXEDH(deepestLever[1] * reaction[2] - deepestLever[2] * reaction[1]);
		cp->hd.aacc[1] += FIXEDH(deepestLever[2] * reaction[0] - deepestLever[0] * reaction[2]);
		cp->hd.aacc[2] += FIXEDH(deepestLever[0] * reaction[1] - deepestLever[1] * reaction[0]);

		//if (lift != 0)
		{
			lever[0] = FIXEDH(lift * deepestNormal[0]);
			lever[1] = FIXEDH(lift * deepestNormal[1]);
			lever[2] = FIXEDH(lift * deepestNormal[2]);

			cp->hd.where.t[0] += lever[0];
			cp->hd.where.t[1] += lever[1];
			cp->hd.where.t[2] += lever[2];

			cp->st.n.fposition[0] += lever[0] * 16;
			cp->st.n.fposition[1] += lever[1] * 16;
			cp->st.n.fposition[2] += lever[2] * 16;

			gte_SetTransMatrix(&cp->hd.where);

			_cl.extraangulardamping = 1;

			if (lift > 120)
				cp->st.n.linearVelocity[1] = 0;
		}
	}

	AddWheelForcesDriver1(cp, &_cl);
	ConvertTorqueToAngularAcceleration(cp, &_cl);

	cp->hd.mayBeColliding = 0;
}