#ifndef WHEELFORCES_H
#define WHEELFORCES_H

extern HANDLING_TYPE handlingType[7];


#ifdef FEAT_REALISTIC_PHYSICS
#define REALISTIC_REPLAY_MAGIC		0x4C414552	// "REAL", marks the replays recorded with realistic physics

extern int gRealisticPhysics;		// setting from config.ini
extern int gRealisticPhysicsActive;	// player cars use it in the current game or replay

extern void InitRealisticPhysics(void);
extern void UpdateBrakePressure(CAR_DATA* cp, u_int pad);
extern int GetGearThrust(CAR_DATA* cp, int thrust);
extern int GetDamagedThrust(CAR_DATA* cp, int thrust);
extern int GetCollisionMass(CAR_DATA* cp, CAR_DATA* other);
extern void GetSteerLimits(CAR_DATA* cp, int* left, int* right);
#endif

extern void StepCars(); // 0x00082BD0
extern void StepOneCar(CAR_DATA *cp); // 0x00081178


#endif
