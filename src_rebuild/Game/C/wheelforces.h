#ifndef WHEELFORCES_H
#define WHEELFORCES_H

extern HANDLING_TYPE handlingType[7];

#ifdef FEAT_AUTO_BRAKE_OPTION
#define NO_AUTO_BRAKE_REPLAY_MAGIC	0x42414F4E	// "NOAB", marks the replays recorded without auto-brake

extern int gAutoBrake;			// setting from config.ini
extern int gAutoBrakeActive;	// player cars use auto-brake in the current game or replay

extern void InitAutoBrake(void);
#endif

extern void StepCars(); // 0x00082BD0
extern void StepOneCar(CAR_DATA *cp); // 0x00081178


#endif
