#ifndef CARCAMERA_H
#define CARCAMERA_H

#ifdef FEAT_CINEMATIC_CAR_CAMERA

extern int gCinematicCarCamera;	// setting from config.ini

extern void StartCarCamera(int playerId, CAR_DATA* cp, LPPEDESTRIAN pPed);
extern int PlaceCarCamera(PLAYER* lp);

#endif // FEAT_CINEMATIC_CAR_CAMERA

#endif
