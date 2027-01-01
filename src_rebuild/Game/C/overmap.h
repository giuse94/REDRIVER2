#ifndef OVERMAP_H
#define OVERMAP_H

#define MAP_SIZE_W	64
#define MAP_SIZE_H	60

extern int gMapXOffset;
extern int gMapYOffset;

extern int map_x_shift;
extern int map_z_shift;

#ifdef FEAT_MINIMAP_NORTH_AT_EDGE
extern int gMinimapNorthAtEdge;		// show the north as a letter at the edge of the minimap, without the arrow
#endif

#ifdef FEAT_MODERN_MINIMAP
extern int gModernMinimap;			// inclined minimap, which shows more of the city when the car goes faster

extern void TiltMinimapPoint(float *x, float *y);
#endif

extern void InitOverheadMap(); // 0x000197BC
extern void ProcessOverlayLump(char *lump_ptr, int lump_size); // 0x00016AE8

extern void DrawTargetBlip(VECTOR *pos, u_char r, u_char g, u_char b, int flags); // 0x00016280
extern void DrawTargetArrow(VECTOR *pos, int flags); // 0x00016578

extern void DrawCopIndicators(void);

extern void DrawOverheadMap(); // 0x00016D14
extern void DrawFullscreenMap();

#ifdef FEAT_FAST_FULLSCREEN_MAP
extern int gFastFullscreenMap;		// draw the fullscreen map with less work for the GPU
extern int gFullscreenMapDrawn;		// the map covers all of this frame, the 3D scene is not needed
#endif

extern u_int Long2DDistance(VECTOR *pPoint1, VECTOR *pPoint2); // 0x00016C0C

#endif
