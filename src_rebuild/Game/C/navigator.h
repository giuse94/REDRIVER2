#ifndef NAVIGATOR_H
#define NAVIGATOR_H

#ifdef FEAT_NAVIGATOR

extern int gNavigator;			// show the route to the mission target on the minimap
extern int gNavigatorOffRoad;	// also go over open ground, see navshortcuts.c

extern void NavigatorReset(void);
extern void DrawNavigatorRoute(int mapScale);
extern void DrawNavigatorFullscreenRoute(int mapScale, int direction, int playerX, int playerY);

#endif // FEAT_NAVIGATOR

#endif
