#ifndef COP_AI_H
#define COP_AI_H

struct COP_SIGHT_DATA
{
	short surroundViewDistance;
	short frontViewDistance;
	short frontViewAngle;
};

extern COP_DATA gCopData;
extern COP_SIGHT_DATA copSightData;
extern VECTOR roadblockLoc;

#ifdef FEAT_SURVIVAL_COP_TWEAKS
typedef struct SURVIVAL_COP_SETTINGS
{
	int difficulty;       // 0 = Easy, 1 = Medium, 2 = Hard (default 2)
	int speedScale;       // 2048..4596 (default 4596)
	int powerScale;       // 2048..4596 (default 4596)
	int felonyScaleLimit; // 0, 512, 1024 (default 1024)
	int respawnTime;      // 0, 160, 320, 640 frames (default 0)
	int batterPlayer;     // 0 = Off, 1 = On (default 1)
	int immortal;         // 0 = Off, 1 = On (default 1)
	int alwaysSpotted;    // 0 = Off, 1 = On (default 1)
} SURVIVAL_COP_SETTINGS;

extern int gSurvivalCopTweaks;			// setting from config.ini
extern int gSurvivalCopTweaksActive;	// used in the current game
extern SURVIVAL_COP_SETTINGS gSurvivalCopSettings;
#endif

extern int numRoadblockCars;
extern int roadblockCount;
extern int copsAreInPursuit;
extern int requestRoadblock;
extern int roadblockDelay;
extern int roadblockDelayDiff[3];
extern int  requestCopCar;
extern int cop_respawn_timer;

extern int pathStraight;
extern VECTOR lastKnownPosition;

extern char last_cop_phrase;

extern char first_offence;

extern int player_position_known;
extern int numActiveCops;

extern void InitCopState(CAR_DATA *cp, char *extraData); // 0x0002F680
extern void InitCops(); // 0x0002D99C

extern void ControlCops(); // 0x0002DAD8
extern void CopControl(CAR_DATA *cp); // 0x0002F60C

extern void PassiveCopTasks(CAR_DATA *cp); // 0x0002F6FC

extern int ReplayLog_Fnarr_He_Said_Log(int val);

#endif
