#include "driver2.h"

#ifdef FEAT_NAVIGATOR

#include "navshortcuts.h"
#include "navigator.h"
#include "dr2roads.h"
#include "event.h"
#include "glaunch.h"
#include "loadview.h"
#include "main.h"
#include "map.h"
#include "mission.h"
#include "models.h"
#include "spool.h"
#include "system.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Off-road shortcuts for the navigator.
//
// The game has only 4 map regions around the player in memory, so shortcuts of the whole city are
// found when it's loaded for the first time, and then they are kept in a file:
//	- ground and objects of all regions are read into a private copy of the level data
//	- they make a grid of small cells: which ground is there, how high, is there something solid
//	- the grid is searched around many places on the roads for ways to the other roads
//	- ways that are shorter than the roads are kept, even if they only cut a corner over the grass
//
// This code must not change anything in the game, so it doesn't use sdGetCell: that one
// changes sdLevel (cops need it) and the planes of the Chicago bridges.

#define NAV_FILE_MAGIC			0x5356414E	// NAVS
#define NAV_FILE_VERSION		2			// change it when shortcuts are searched in a different way

#define NAV_REGION_UNITS		65536
#define NAV_MAX_REGIONS			1024
#define NAV_MAX_AREAS			64
#define NAV_MAX_REGION_OBJECTS	16384

#define NAV_CELL_UNITS			256
#define NAV_REGION_CELLS		(NAV_REGION_UNITS / NAV_CELL_UNITS)
#define NAV_GROUND_LEVELS		2			// bridges and tunnels, more than that is very rare

#define NAV_CLEARANCE			300.0f		// from the way to the solid objects, a bit more than 2 meters
#define NAV_UNKNOWN_CLEARANCE	1000.0f		// from the objects which size is not known
#define NAV_CAR_BOTTOM			20			// lower things don't stop the car
#define NAV_CAR_TOP				190
#define NAV_CAR_LENGTH			411.0f		// half size of the usual car with some reserve, see CarBuildingCollision
#define NAV_CAR_WIDTH			190.0f
#define NAV_CAR_STEP			48.0f
#define NAV_MAX_CAR_STEP		60			// height difference on such distance
#define NAV_MAX_NEAR_BOXES		2048
#define NAV_CORNER_STEPS		8
#define NAV_MAX_STEP			90			// height difference between neighbour cells, about 19 degrees
#define NAV_MAX_DIAGONAL_STEP	127

#define NAV_PLACE_STEP			4096.0f		// distance between the places on the road to search from
#define NAV_MAX_WAY				42000		// the longest off-road way
#define NAV_START_ROAD			3500.0f		// how far to go along the first road
#define NAV_SAME_ROAD			8000.0f		// shortcuts to the same road can't be shorter
#define NAV_MAX_CENTRE_DIST		16384.0f

// any ground is as good as the road, but don't keep many almost equal ways
#define NAV_MIN_SAVING			(10.0f * NAV_UNITS_PER_METER)

#define NAV_WINDOW				336			// size of the searched area in cells
#define NAV_WINDOW_NODES		(NAV_WINDOW * NAV_WINDOW * NAV_GROUND_LEVELS)
#define NAV_BUCKET_COST			64
#define NAV_NUM_BUCKETS			(NAV_MAX_WAY / NAV_BUCKET_COST + 1)
#define NAV_MAX_QUEUE			(NAV_WINDOW_NODES * 4)
#define NAV_MAX_ARRIVALS		512

enum NAV_GROUND_TYPE
{
	NAV_GROUND_NONE = 0,
	NAV_GROUND_BAD,				// water, moving bridges, boats
	NAV_GROUND_ROAD,
	NAV_GROUND_HARD,
	NAV_GROUND_GRASS,
	NAV_GROUND_SAND,

	NAV_GROUND_TYPE_MASK = 0x7F,
	NAV_GROUND_BLOCKED = 0x80,	// something solid is too close
};

struct NAV_GROUND
{
	int height;
	int surface;
};

struct NAV_REGION
{
	short* roadMap;
	short height[NAV_GROUND_LEVELS][NAV_REGION_CELLS * NAV_REGION_CELLS];
	u_char type[NAV_GROUND_LEVELS][NAV_REGION_CELLS * NAV_REGION_CELLS];
};

// solid box of the object
struct NAV_BOX
{
	float x, z;
	float sn, cs;
	float sizeX, sizeZ;
	float radius;						// together with the car
	int bottom, top;
};

struct NAV_WAY_POINT
{
	int x, z;
	int height;
};

// found way, not sure if it's needed
struct NAV_CANDIDATE
{
	int road[2];
	float along[2];
	float length;
	float cost;							// with turns
	int firstPoint;
	int numPoints;
};

struct NAV_ARRIVAL
{
	int road;
	int part;
	int node;
	int cost;
	float along;
};

struct NAV_QUEUE_ENTRY
{
	int node;
	int next;
};

struct NAV_FILE_HEADER
{
	int magic;
	int version;
	u_int mapHash;
	u_int dataHash;
	int numShortcuts;
	int numPoints;
};

// big temporary arrays of the search
struct NAV_WORK
{
	NAV_REGION* regions[NAV_MAX_REGIONS];
	MODEL** areaModels[NAV_MAX_AREAS];
	u_char objectDone[NAV_MAX_REGION_OBJECTS];

	NAV_BOX* boxes;
	int numBoxes, maxBoxes;
	int nearBoxes[NAV_MAX_NEAR_BOXES];

	int cost[NAV_WINDOW_NODES];
	u_char from[NAV_WINDOW_NODES];		// direction and level of the previous cell
	int visited[NAV_WINDOW_NODES];
	int numVisited;

	int buckets[NAV_NUM_BUCKETS];
	NAV_QUEUE_ENTRY queue[NAV_MAX_QUEUE];
	int queueSize;

	NAV_ARRIVAL arrivals[NAV_MAX_ARRIVALS];
	int numArrivals;

	NAV_CANDIDATE* candidates;
	int numCandidates, maxCandidates;

	NAV_WAY_POINT* points;
	int numPoints, maxPoints;

	int windowX, windowZ;				// first cell of the searched area
	int failed;							// not enough memory
};

extern char* LevelFiles[];
extern short* sdGetBSP(sdNode* node, XYPAIR* pos);
extern int sdHeightOnPlane(VECTOR* pos, sdPlane* plane);

NAV_SHORTCUT navShortcuts[NAV_MAX_SHORTCUTS];
int navNumShortcuts = 0;
static int navShortcutsLoaded = 0;		// for the current level, even if there are none

extern int permanentModelSlotBitfield[MAX_MODEL_SLOTS / 32];
NAV_SHORTCUT_POINT* navShortcutPoints = NULL;

static int navNumShortcutPoints = 0;

static NAV_WORK* navWork = NULL;
static char* navMapData = NULL;			// CITYLUMP_SPOOL
static int navMapDataSize = 0;

static const signed char navDirX[8] = { 1, -1, 0, 0, 1, 1, -1, -1 };
static const signed char navDirZ[8] = { 0, 0, 1, -1, 1, -1, 1, -1 };

//-----------------------------------------------------------------------------
// Level data

static Spool* NavGetRegionInfo(int region)
{
	if (spoolinfo_offsets[region] == 0xFFFF)
		return NULL;

	return (Spool*)(RegionSpoolInfo + spoolinfo_offsets[region]);
}

static char* NavGetSectors(int sector, int count)
{
	if (sector < 0 || count <= 0 || (sector + count) * CDSECTOR_SIZE > navMapDataSize)
		return NULL;

	return navMapData + sector * CDSECTOR_SIZE;
}

static int NavCellToWorld(int cell, int halfSize)
{
	return cell * NAV_CELL_UNITS + NAV_CELL_UNITS / 2 + 512 - halfSize;
}

static int NavWorldToCell(float pos, int halfSize)
{
	return (int)floorf((pos - 512.0f + halfSize) / NAV_CELL_UNITS);
}

// returns -1 if there is a hole
static int NavGetPlaneIndex(short* surface, sdNode* nodeData, XYPAIR* cell)
{
	if (*surface & 0x4000)
		surface = sdGetBSP(&nodeData[*surface & 0x3fff], cell);

	return *surface == 0x7fff ? -1 : *surface;
}

// same as sdGetCell, but gets all ground levels from top to bottom and only reads
static int NavReadGround(short* buffer, int x, int z, NAV_GROUND* ground)
{
	sdPlane* planeData;
	sdPlane* plane;
	short* bspData;
	sdNode* nodeData;
	short* surface;
	short* level;
	short* used;
	VECTOR pos;
	XYPAIR cell;
	int count, layered, last, index, height;

	if (*buffer != 2)
		return 0;

	planeData = (sdPlane*)((char*)buffer + buffer[1]);
	bspData = (short*)((char*)buffer + buffer[2]);
	nodeData = (sdNode*)((char*)buffer + buffer[3]);

	surface = &buffer[(x - 512 >> 10 & 63) + (z - 512 >> 10 & 63) * 64 + 4];

	if (*surface == -1)
		return 0;

	cell.x = x - 512 & 1023;
	cell.y = z - 512 & 1023;

	pos.vx = x;
	pos.vy = 0;
	pos.vz = z;

	layered = (*surface & 0x6000) == 0x2000;

	// pairs of height limit and surface, the last limit is -0x8000
	if (layered)
		surface = &bspData[*surface & 0x1fff];

	count = 0;

	for (level = surface, last = 0; !last && count < NAV_GROUND_LEVELS; level += 2)
	{
		last = !layered || *level == -0x8000;
		index = NavGetPlaneIndex(layered ? level + 1 : level, nodeData, &cell);

		if (index == -1)
			continue;

		plane = &planeData[index];

		if (*(int*)plane == -1)
			continue;

		// moving planes have no height here
		height = plane->surface >= 16 && plane->surface < 32 ? 0 : sdHeightOnPlane(&pos, plane);

		if (layered)
		{
			// levels could be too close to each other, make sure that the car on this one stays there
			for (used = surface; *used != -0x8000 && -256 - height > *used; used += 2) {}
			for (; *used != -0x8000 && NavGetPlaneIndex(used + 1, nodeData, &cell) == -1; used += 2) {}

			if (used != level)
				continue;
		}

		ground[count].surface = plane->surface;
		ground[count].height = height;
		count++;
	}

	return count;
}

// gets the same ground as sdGetCell does for the car at this height
static int NavReadGroundAt(short* buffer, int x, int z, int height, NAV_GROUND* ground)
{
	sdPlane* plane;
	short* surface;
	sdNode* nodeData;
	VECTOR pos;
	XYPAIR cell;
	int index;

	if (*buffer != 2)
		return 0;

	nodeData = (sdNode*)((char*)buffer + buffer[3]);
	surface = &buffer[(x - 512 >> 10 & 63) + (z - 512 >> 10 & 63) * 64 + 4];

	if (*surface == -1)
		return 0;

	cell.x = x - 512 & 1023;
	cell.y = z - 512 & 1023;

	if ((*surface & 0x6000) == 0x2000)
	{
		surface = (short*)((char*)buffer + buffer[2]) + (*surface & 0x1fff);

		while (*surface != -0x8000 && -256 - height > *surface)
			surface += 2;

		while (*surface != -0x8000 && NavGetPlaneIndex(surface + 1, nodeData, &cell) == -1)
			surface += 2;

		surface++;
	}

	index = NavGetPlaneIndex(surface, nodeData, &cell);

	if (index == -1)
		return 0;

	plane = (sdPlane*)((char*)buffer + buffer[1]) + index;

	if (*(int*)plane == -1)
		return 0;

	pos.vx = x;
	pos.vy = height;
	pos.vz = z;

	ground->surface = plane->surface;
	ground->height = plane->surface >= 16 && plane->surface < 32 ? 0 : sdHeightOnPlane(&pos, plane);

	return 1;
}

static int NavGetGroundType(int surface)
{
	if (surface >= 32)
		return NAV_GROUND_ROAD;

	switch (surface)
	{
		case SURF_CONCRETE:
		case SURF_ALLEY:
		case 12:				// between road and pavement, drives like concrete
			return NAV_GROUND_HARD;
		case SURF_GRASS:
			return NAV_GROUND_GRASS;
		case SURF_SAND:
			return NAV_GROUND_SAND;
	}

	return NAV_GROUND_BAD;
}

static NAV_REGION* NavGetCell(int cellX, int cellZ, int* index)
{
	int regionX, regionZ;

	regionX = cellX >> 8;
	regionZ = cellZ >> 8;

	if (regionX < 0 || regionZ < 0 || regionX >= regions_across || regionZ >= regions_down)
		return NULL;

	*index = (cellZ & 255) * NAV_REGION_CELLS + (cellX & 255);

	return navWork->regions[regionX + regionZ * regions_across];
}

// number of the road in this cell, or -1
static int NavGetCellRoad(int cellX, int cellZ, int level)
{
	NAV_GROUND ground[NAV_GROUND_LEVELS];
	NAV_REGION* region;
	int index;

	region = NavGetCell(cellX, cellZ, &index);

	if (!region || NavReadGround(region->roadMap, NavCellToWorld(cellX, units_across_halved),
		NavCellToWorld(cellZ, units_down_halved), ground) <= level)
		return -1;

	return NavSurfaceToRoad(ground[level].surface - 32);
}

// finds the ground level of the road in this cell, or -1. Ground under some viaducts has the same road
// number, and it's not possible to get there from the road
static int NavGetRoadLevel(int cellX, int cellZ, int road)
{
	int level, found;

	found = -1;

	for (level = 0; level < NAV_GROUND_LEVELS; level++)
	{
		if (NavGetCellRoad(cellX, cellZ, level) != road)
			continue;

		if (found != -1)
			return -1;

		found = level;
	}

	return found;
}

static int NavLoadGround(void)
{
	NAV_GROUND ground[NAV_GROUND_LEVELS];
	NAV_REGION* region;
	Spool* spool;
	char* data;
	int i, x, z, level, count, index;

	for (i = 0; i < regions_across * regions_down; i++)
	{
		spool = NavGetRegionInfo(i);

		if (!spool)
			continue;

		data = NavGetSectors(spool->offset + spool->cell_data_size[0] + spool->cell_data_size[1] + spool->cell_data_size[2],
			spool->roadm_size);

		if (!data)
			continue;

		region = (NAV_REGION*)calloc(1, sizeof(NAV_REGION));

		if (!region)
			return 0;

		navWork->regions[i] = region;
		region->roadMap = (short*)(data + 4 + *(int*)data);

		for (z = 0; z < NAV_REGION_CELLS; z++)
		{
			for (x = 0; x < NAV_REGION_CELLS; x++)
			{
				count = NavReadGround(region->roadMap,
					NavCellToWorld(i % regions_across * NAV_REGION_CELLS + x, units_across_halved),
					NavCellToWorld(i / regions_across * NAV_REGION_CELLS + z, units_down_halved), ground);

				index = z * NAV_REGION_CELLS + x;

				for (level = 0; level < count; level++)
				{
					region->height[level][index] = ground[level].height;
					region->type[level][index] = NavGetGroundType(ground[level].surface);
				}
			}
		}
	}

	return 1;
}

//-----------------------------------------------------------------------------
// Solid objects

// box axes are (sn, cs) with sizeZ and (cs, -sn) with sizeX
static void NavBlockBox(float x, float z, float angle, float sizeX, float sizeZ, int bottom, int top, float clearance)
{
	NAV_REGION* region;
	float sn, cs, extentX, extentZ, dx, dz, distX, distZ;
	int cellX, cellZ, minX, maxX, minZ, maxZ, index, level, height;

	sn = sinf(angle);
	cs = cosf(angle);

	extentX = fabsf(sn) * sizeZ + fabsf(cs) * sizeX + clearance;
	extentZ = fabsf(cs) * sizeZ + fabsf(sn) * sizeX + clearance;

	minX = NavWorldToCell(x - extentX, units_across_halved);
	maxX = NavWorldToCell(x + extentX, units_across_halved);
	minZ = NavWorldToCell(z - extentZ, units_down_halved);
	maxZ = NavWorldToCell(z + extentZ, units_down_halved);

	for (cellZ = minZ; cellZ <= maxZ; cellZ++)
	{
		for (cellX = minX; cellX <= maxX; cellX++)
		{
			region = NavGetCell(cellX, cellZ, &index);

			if (!region)
				continue;

			dx = NavCellToWorld(cellX, units_across_halved) - x;
			dz = NavCellToWorld(cellZ, units_down_halved) - z;

			distZ = NavMax(0.0f, fabsf(dx * sn + dz * cs) - sizeZ);
			distX = NavMax(0.0f, fabsf(dx * cs - dz * sn) - sizeX);

			if (distX * distX + distZ * distZ > clearance * clearance)
				continue;

			for (level = 0; level < NAV_GROUND_LEVELS; level++)
			{
				height = region->height[level][index];

				if (top > height + NAV_CAR_BOTTOM && bottom < height + NAV_CAR_TOP)
					region->type[level][index] |= NAV_GROUND_BLOCKED;
			}
		}
	}
}

static void NavAddBox(float x, float z, float angle, float sizeX, float sizeZ, int bottom, int top)
{
	NAV_BOX* boxes;
	NAV_BOX* box;
	int maxBoxes;

	NavBlockBox(x, z, angle, sizeX, sizeZ, bottom, top, NAV_CLEARANCE);

	if (navWork->numBoxes == navWork->maxBoxes)
	{
		maxBoxes = navWork->maxBoxes * 2 + 16384;
		boxes = (NAV_BOX*)realloc(navWork->boxes, maxBoxes * sizeof(NAV_BOX));

		if (!boxes)
		{
			navWork->failed = 1;
			return;
		}

		navWork->boxes = boxes;
		navWork->maxBoxes = maxBoxes;
	}

	box = &navWork->boxes[navWork->numBoxes++];
	box->x = x;
	box->z = z;
	box->sn = sinf(angle);
	box->cs = cosf(angle);
	box->sizeX = sizeX;
	box->sizeZ = sizeZ;
	box->radius = sqrtf(sizeX * sizeX + sizeZ * sizeZ) + sqrtf(NAV_CAR_LENGTH * NAV_CAR_LENGTH + NAV_CAR_WIDTH * NAV_CAR_WIDTH);
	box->bottom = bottom;
	box->top = top;
}

// if the game is already started, the other slots have models of the area where the player is
static int NavIsPermanentModel(int type)
{
	return modelpointers[type] != &dummyModel && (permanentModelSlotBitfield[type >> 5] & 1 << (type & 31));
}

// models of the city areas are loaded in the game only when the player gets there
static MODEL** NavGetAreaModels(int area)
{
	MODEL** models;
	u_short* numbers;
	char* data;
	char* end;
	int offset, length, i, size;

	if (area >= NAV_MAX_AREAS || !GetAreaModelsLocation(area, &offset, &length))
		return NULL;

	if (navWork->areaModels[area])
		return navWork->areaModels[area];

	data = NavGetSectors(offset, length);

	if (!data)
		return NULL;

	models = (MODEL**)calloc(MAX_MODEL_SLOTS, sizeof(MODEL*));

	if (!models)
	{
		navWork->failed = 1;
		return NULL;
	}

	navWork->areaModels[area] = models;

	// see init_spooled_models
	end = data + (length - 1) * CDSECTOR_SIZE;
	numbers = (u_short*)end;

	for (i = 0; i < numbers[0] && data < end; i++)
	{
		size = *(int*)data;

		if (size < 0 || size > end - data)
			break;

		if (numbers[i + 1] < MAX_MODEL_SLOTS)
			models[numbers[i + 1]] = (MODEL*)(data + 4);

		data += size + 4;
	}

	return models;
}

static MODEL* NavFindModel(MODEL** areaModels, int type)
{
	if (type < 0 || type >= MAX_MODEL_SLOTS)
		return NULL;

	if (NavIsPermanentModel(type))
		return modelpointers[type];

	return areaModels ? areaModels[type] : NULL;
}

// same boxes as in CheckScenaryCollisions. Returns 0 if the model is not known
static int NavBlockObject(CELL_OBJECT* object, MODEL** areaModels)
{
	COLLISION_PACKET* collide;
	MODEL* model;
	MODEL* parent;
	char* block;
	float sn, cs, x, z;
	int count, height;

	model = NavFindModel(areaModels, object->type);

	if (!model)
		return 0;

	parent = model;

	if (model->instance_number != -1)
		parent = NavFindModel(areaModels, model->instance_number);

	if (!parent)
		return 0;

	// can be driven through
	if ((model->flags2 & (MODEL_FLAG_CHAIR | MODEL_FLAG_SMASHABLE)) || (model->shape_flags & SHAPE_FLAG_NOCOLLIDE))
		return 1;

	if (parent->collision_block <= 0)
		return 1;

	block = (char*)parent + parent->collision_block;
	count = *(int*)block;
	collide = (COLLISION_PACKET*)(block + sizeof(int));

	sn = RSIN(object->yang * 64) / 4096.0f;
	cs = RCOS(object->yang * 64) / 4096.0f;

	while (count-- > 0)
	{
		x = object->pos.vx + collide->xpos * cs + collide->zpos * sn;
		z = object->pos.vz - collide->xpos * sn + collide->zpos * cs;
		height = -(object->pos.vy + collide->ypos);

		NavAddBox(x, z, (object->yang + collide->yang) * (3.14159265f / 32.0f), collide->xsize * 0.5f, collide->zsize * 0.5f,
			height - collide->ysize / 2, height + collide->ysize / 2);

		collide++;
	}

	return 1;
}

// see unpack_cellpointers
static int NavUnpackCellPointers(char* data, u_short* pointers)
{
	u_short* source;
	int i, packType, bits;

	packType = *(int*)(data + 4);
	source = (u_short*)(data + 8);
	bits = 0;

	for (i = 0; i < 1024; i++)
	{
		if (packType == 1)
		{
			pointers[i] = *source++;
		}
		else if (packType == 2)
		{
			if ((i & 15) == 0)
				bits = *source++;

			pointers[i] = (bits & (0x8000 >> (i & 15))) ? *source++ : 0xFFFF;
		}
		else
		{
			return 0;
		}
	}

	return 1;
}

static void NavLoadRegionObjects(int region, Spool* spool)
{
	u_short pointers[1024];
	MODEL** areaModels[3];
	CELL_DATA* cellData;
	CELL_DATA* cell;
	PACKED_CELL_OBJECT* objects;
	PACKED_CELL_OBJECT* ppco;
	CELL_OBJECT object;
	XZPAIR nearCell;
	char* data;
	int i, j, numAreas, num, numObjects, numCells, first, known;

	data = NavGetSectors(spool->offset, spool->cell_data_size[0] + spool->cell_data_size[1] + spool->cell_data_size[2]);

	if (!data || !NavUnpackCellPointers(data, pointers))
		return;

	cellData = (CELL_DATA*)(data + spool->cell_data_size[1] * CDSECTOR_SIZE);
	objects = (PACKED_CELL_OBJECT*)((char*)cellData + spool->cell_data_size[0] * CDSECTOR_SIZE);

	numCells = spool->cell_data_size[0] * CDSECTOR_SIZE / sizeof(CELL_DATA);
	numObjects = spool->cell_data_size[2] * CDSECTOR_SIZE / sizeof(PACKED_CELL_OBJECT);

	// the same model slot could be used by different models, depending on the area
	numAreas = 0;

	if (spool->super_region != 0xFF)
		areaModels[numAreas++] = NavGetAreaModels(spool->super_region);

	for (i = 0; i < spool->num_connected_areas && i < 2; i++)
		areaModels[numAreas++] = NavGetAreaModels(spool->connected_areas[i] & 0x3f);

	if (numAreas == 0)
		areaModels[numAreas++] = NULL;

	ClearMem((char*)navWork->objectDone, sizeof(navWork->objectDone));

	first = num_straddlers + cell_objects_add[(region % regions_across & 1) + (region / regions_across & 1) * 2];

	for (i = 0; i < 1024; i++)
	{
		if (pointers[i] >= numCells)
			continue;

		nearCell.x = (region % regions_across * MAP_REGION_SIZE + i % MAP_REGION_SIZE - cells_across / 2) * MAP_CELL_SIZE;
		nearCell.z = (region / regions_across * MAP_REGION_SIZE + i / MAP_REGION_SIZE - cells_down / 2) * MAP_CELL_SIZE;

		// see GetFirstPackedCop and GetNextPackedCop
		for (cell = &cellData[pointers[i]]; cell < cellData + numCells && !(cell->num & 0x4000); cell++)
		{
			num = cell->num & 16383;

			if (!navWork->objectDone[num])
			{
				navWork->objectDone[num] = 1;
				ppco = NULL;

				if (num < num_straddlers)
					ppco = &cell_objects[num];
				else if (num >= first && num - first < numObjects)
					ppco = &objects[num - first];

				if (ppco && !(ppco->value == 0xffff && (ppco->pos.vy & 1)))
				{
					object.pos.vx = nearCell.x + (short)(ppco->pos.vx - nearCell.x);
					object.pos.vz = nearCell.z + (short)(ppco->pos.vz - nearCell.z);
					object.pos.vy = (short)ppco->pos.vy >> 1;
					object.yang = ppco->value & 63;
					object.type = (ppco->value >> 6) | ((ppco->pos.vy & 1) << 10);

					known = 0;

					for (j = 0; j < numAreas; j++)
						known |= NavBlockObject(&object, areaModels[j]);

					if (!known)
						NavBlockBox(object.pos.vx, object.pos.vz, 0.0f, 0.0f, 0.0f, -32768, 32767, NAV_UNKNOWN_CLEARANCE);
				}
			}

			if (cell->num & 0x8000)
				break;
		}
	}
}

static void NavLoadObjects(void)
{
	XZPAIR min, max;
	Spool* spool;
	int i;

	for (i = 0; i < regions_across * regions_down; i++)
	{
		spool = NavGetRegionInfo(i);

		if (spool)
			NavLoadRegionObjects(i, spool);
	}

	// gates, doors and trains are not a part of the map
	for (i = 0; GetEventObstacle(i, &min, &max); i++)
	{
		NavBlockBox((min.x + max.x) * 0.5f, (min.z + max.z) * 0.5f, 0.0f, (max.x - min.x) * 0.5f, (max.z - min.z) * 0.5f,
			-32768, 32767, NAV_CLEARANCE);
	}
}

//-----------------------------------------------------------------------------
// Off-road search

// finds the ground level where the car gets from the neighbour cell, or -1 if there is no way
static int NavStepToCell(int cellX, int cellZ, int height, int maxStep, int* newHeight, int* type)
{
	NAV_REGION* region;
	int index, level, best, diff, bestDiff;

	region = NavGetCell(cellX, cellZ, &index);

	if (!region)
		return -1;

	best = -1;
	bestDiff = maxStep + 1;

	for (level = 0; level < NAV_GROUND_LEVELS; level++)
	{
		if (region->type[level][index] == NAV_GROUND_NONE)
			continue;

		diff = abs(region->height[level][index] - height);

		if (diff < bestDiff)
		{
			bestDiff = diff;
			best = level;
		}
	}

	if (best == -1)
		return -1;

	*type = region->type[best][index];

	// it includes blocked cells
	if (*type < NAV_GROUND_ROAD || *type > NAV_GROUND_SAND)
		return -1;

	*newHeight = region->height[best][index];

	return best;
}

// checks if the car can go straight between two places
static int NavCheckLine(float x0, float z0, int height, float x1, float z1, int* endHeight, int* endLevel)
{
	int i, steps, cellX, cellZ, lastX, lastZ, level, type;

	steps = (int)(NavDistance(x0, z0, x1, z1) / (NAV_CELL_UNITS / 4)) + 1;
	lastX = lastZ = -1;
	level = -1;

	for (i = 0; i <= steps; i++)
	{
		cellX = NavWorldToCell(x0 + (x1 - x0) * i / steps, units_across_halved);
		cellZ = NavWorldToCell(z0 + (z1 - z0) * i / steps, units_down_halved);

		if (cellX == lastX && cellZ == lastZ)
			continue;

		level = NavStepToCell(cellX, cellZ, height, NAV_MAX_DIAGONAL_STEP, &height, &type);

		if (level == -1)
			return 0;

		lastX = cellX;
		lastZ = cellZ;
	}

	*endHeight = height;
	*endLevel = level;

	return 1;
}

// checks if the car can go from the middle of the road straight to its side
static int NavCheckRoadSide(int road, float along, NAV_WAY_POINT* side, NAV_WAY_POINT* centre)
{
	float x, z;
	int level;

	NavPointOnRoad(&navRoads[road], along, &x, &z);

	if (NavDistance(x, z, side->x, side->z) > NAV_MAX_CENTRE_DIST)
		return 0;

	if (!NavCheckLine(side->x, side->z, side->height, x, z, &centre->height, &level))
		return 0;

	centre->x = (int)x;
	centre->z = (int)z;

	return NavGetRoadLevel(NavWorldToCell(x, units_across_halved), NavWorldToCell(z, units_down_halved), road) == level;
}

static void NavGetNodePoint(int node, NAV_WAY_POINT* point)
{
	NAV_REGION* region;
	int cellX, cellZ, index;

	cellX = navWork->windowX + node / NAV_GROUND_LEVELS % NAV_WINDOW;
	cellZ = navWork->windowZ + node / NAV_GROUND_LEVELS / NAV_WINDOW;

	region = NavGetCell(cellX, cellZ, &index);

	point->x = NavCellToWorld(cellX, units_across_halved);
	point->z = NavCellToWorld(cellZ, units_down_halved);
	point->height = region->height[node % NAV_GROUND_LEVELS][index];
}

static int NavGetPrevNode(int node)
{
	int from, dir, cell;

	from = navWork->from[node];

	if (from == 0xFF)
		return -1;

	dir = from & 7;
	cell = node / NAV_GROUND_LEVELS - navDirX[dir] - navDirZ[dir] * NAV_WINDOW;

	return cell * NAV_GROUND_LEVELS + (from >> 3);
}

static int NavGetNodeType(int node)
{
	NAV_REGION* region;
	int index;

	region = NavGetCell(navWork->windowX + node / NAV_GROUND_LEVELS % NAV_WINDOW,
		navWork->windowZ + node / NAV_GROUND_LEVELS / NAV_WINDOW, &index);

	return region->type[node % NAV_GROUND_LEVELS][index];
}

static void NavPushNode(int node, int cost, int from)
{
	int bucket;

	if (cost >= NAV_MAX_WAY || cost >= navWork->cost[node] || navWork->queueSize >= NAV_MAX_QUEUE)
		return;

	if (navWork->cost[node] == INT_MAX)
		navWork->visited[navWork->numVisited++] = node;

	navWork->cost[node] = cost;
	navWork->from[node] = from;

	bucket = cost / NAV_BUCKET_COST;

	navWork->queue[navWork->queueSize].node = node;
	navWork->queue[navWork->queueSize].next = navWork->buckets[bucket];
	navWork->buckets[bucket] = navWork->queueSize++;
}

// remembers the best way to every part of the road
static void NavAddArrival(int road, float along, int node, int cost)
{
	NAV_WAY_POINT side, centre;
	NAV_ARRIVAL* arrival;
	int i, part;

	part = (int)(along / NAV_PLACE_STEP);

	for (i = 0; i < navWork->numArrivals; i++)
	{
		arrival = &navWork->arrivals[i];

		if (arrival->road == road && arrival->part == part)
			break;
	}

	if (i == NAV_MAX_ARRIVALS || (i < navWork->numArrivals && navWork->arrivals[i].cost <= cost))
		return;

	// there could be a wall between the side and the middle
	NavGetNodePoint(node, &side);

	if (!NavCheckRoadSide(road, along, &side, &centre))
		return;

	if (i == navWork->numArrivals)
		navWork->numArrivals++;

	arrival = &navWork->arrivals[i];
	arrival->road = road;
	arrival->part = part;
	arrival->node = node;
	arrival->cost = cost;
	arrival->along = along;
}

// goes off-road from the place on the road in all directions, but not through the other roads
static int NavSearchOffRoad(int startRoad, float startAlong)
{
	NAV_REGION* region;
	float x, z, along;
	int i, entry, bucket, node, startNode, cost, level, index, cellX, cellZ, windowX, windowZ;
	int road, fromOffRoad, dir, height, newHeight, type, newLevel, stepCost;

	for (i = 0; i < navWork->numVisited; i++)
		navWork->cost[navWork->visited[i]] = INT_MAX;

	navWork->numVisited = 0;
	navWork->queueSize = 0;
	navWork->numArrivals = 0;

	for (i = 0; i < NAV_NUM_BUCKETS; i++)
		navWork->buckets[i] = -1;

	NavPointOnRoad(&navRoads[startRoad], startAlong, &x, &z);

	cellX = NavWorldToCell(x, units_across_halved);
	cellZ = NavWorldToCell(z, units_down_halved);

	navWork->windowX = cellX - NAV_WINDOW / 2;
	navWork->windowZ = cellZ - NAV_WINDOW / 2;

	region = NavGetCell(cellX, cellZ, &index);

	if (!region)
		return 0;

	level = NavGetRoadLevel(cellX, cellZ, startRoad);

	// it includes blocked cells
	if (level == -1 || region->type[level][index] != NAV_GROUND_ROAD)
		return 0;

	startNode = (NAV_WINDOW / 2 * NAV_WINDOW + NAV_WINDOW / 2) * NAV_GROUND_LEVELS + level;
	NavPushNode(startNode, 0, 0xFF);

	for (bucket = 0; bucket < NAV_NUM_BUCKETS; bucket++)
	{
		while ((entry = navWork->buckets[bucket]) != -1)
		{
			navWork->buckets[bucket] = navWork->queue[entry].next;

			node = navWork->queue[entry].node;
			cost = navWork->cost[node];

			// already found a better way
			if (cost / NAV_BUCKET_COST != bucket)
				continue;

			level = node % NAV_GROUND_LEVELS;
			windowX = node / NAV_GROUND_LEVELS % NAV_WINDOW;
			windowZ = node / NAV_GROUND_LEVELS / NAV_WINDOW;
			cellX = navWork->windowX + windowX;
			cellZ = navWork->windowZ + windowZ;

			region = NavGetCell(cellX, cellZ, &index);
			height = region->height[level][index];

			if (region->type[level][index] == NAV_GROUND_ROAD && node != startNode)
			{
				road = NavGetCellRoad(cellX, cellZ, level);

				if (road == -1 || !navRoads[road].linked)
					continue;

				NavProjectOnRoad(&navRoads[road], NavCellToWorld(cellX, units_across_halved),
					NavCellToWorld(cellZ, units_down_halved), &along);

				fromOffRoad = NavGetNodeType(NavGetPrevNode(node)) != NAV_GROUND_ROAD;

				if (fromOffRoad || road != startRoad || fabsf(along - startAlong) > NAV_START_ROAD)
				{
					if (fromOffRoad && (road != startRoad || fabsf(along - startAlong) > NAV_SAME_ROAD))
						NavAddArrival(road, along, node, cost);

					continue;
				}
			}

			if (windowX < 1 || windowZ < 1 || windowX >= NAV_WINDOW - 1 || windowZ >= NAV_WINDOW - 1)
				continue;

			for (dir = 0; dir < 8; dir++)
			{
				newLevel = NavStepToCell(cellX + navDirX[dir], cellZ + navDirZ[dir], height,
					dir < 4 ? NAV_MAX_STEP : NAV_MAX_DIAGONAL_STEP, &newHeight, &type);

				if (newLevel == -1)
					continue;

				stepCost = dir < 4 ? NAV_CELL_UNITS : NAV_CELL_UNITS * 181 / 128;

				NavPushNode((node / NAV_GROUND_LEVELS + navDirX[dir] + navDirZ[dir] * NAV_WINDOW) * NAV_GROUND_LEVELS + newLevel,
					cost + stepCost, dir | (level << 3));
			}
		}
	}

	return navWork->numArrivals;
}

static int NavAddWayPoint(NAV_WAY_POINT* point)
{
	NAV_WAY_POINT* points;
	int maxPoints;

	if (navWork->numPoints == navWork->maxPoints)
	{
		maxPoints = navWork->maxPoints * 2 + 16384;
		points = (NAV_WAY_POINT*)realloc(navWork->points, maxPoints * sizeof(NAV_WAY_POINT));

		if (!points)
		{
			navWork->failed = 1;
			return 0;
		}

		navWork->points = points;
		navWork->maxPoints = maxPoints;
	}

	navWork->points[navWork->numPoints++] = *point;
	return 1;
}

// replaces the way from cell to cell with few straight lines
static int NavStraightenWay(NAV_WAY_POINT* points, int count)
{
	NAV_WAY_POINT* from;
	int i, step, last, numPoints, height, level;

	numPoints = 1;
	last = 0;

	while (last < count - 1)
	{
		// the next point is always reachable, look for the farthest one with less and less steps
		from = &points[numPoints - 1];
		i = last + 1;

		for (step = count - 1 - i; step > 0; step /= 2)
		{
			while (i + step < count && NavCheckLine(from->x, from->z, from->height, points[i + step].x, points[i + step].z, &height, &level) &&
				height == points[i + step].height)
				i += step;
		}

		points[numPoints++] = points[i];
		last = i;
	}

	return numPoints;
}

// length of the way and the cheapest turns at its ends
static void NavGetWayCost(NAV_CANDIDATE* candidate, NAV_WAY_POINT* points)
{
	NAV_WAY_POINT* from;
	NAV_WAY_POINT* to;
	float dx, dz;
	int i;

	candidate->length = 0.0f;

	for (i = 1; i < candidate->numPoints; i++)
		candidate->length += NavDistance(points[i - 1].x, points[i - 1].z, points[i].x, points[i].z);

	candidate->cost = candidate->length;

	for (i = 0; i < 2; i++)
	{
		from = &points[i == 0 ? 0 : candidate->numPoints - 1];
		to = i == 0 ? from + 1 : from - 1;

		dx = to->x - from->x;
		dz = to->z - from->z;

		candidate->cost += NavMin(NavGetShortcutTurns(candidate->road[i], candidate->along[i], dx, dz),
			NavGetShortcutTurns(candidate->road[i], candidate->along[i], -dx, -dz));
	}
}

// checks that the way by roads (or by other shortcuts) is long enough. Needs NavSearch from the other place
static int NavIsUseful(int startRoad, float startAlong, int road, float along, float cost)
{
	int node;

	if (road == startRoad && fabsf(along - startAlong) < cost + NAV_MIN_SAVING)
		return 0;

	return NavGetCost(road, along, &node) >= cost + NAV_MIN_SAVING;
}

static void NavAddCandidate(int startRoad, NAV_ARRIVAL* arrival)
{
	NAV_CANDIDATE* candidates;
	NAV_CANDIDATE* candidate;
	NAV_WAY_POINT point, side, centre, startCentre;
	float along;
	int maxCandidates, node, prevNode;

	if (navWork->numCandidates == navWork->maxCandidates)
	{
		maxCandidates = navWork->maxCandidates * 2 + 1024;
		candidates = (NAV_CANDIDATE*)realloc(navWork->candidates, maxCandidates * sizeof(NAV_CANDIDATE));

		if (!candidates)
		{
			navWork->failed = 1;
			return;
		}

		navWork->candidates = candidates;
		navWork->maxCandidates = maxCandidates;
	}

	NavGetNodePoint(arrival->node, &side);

	if (!NavCheckRoadSide(arrival->road, arrival->along, &side, &centre))
		return;

	candidate = &navWork->candidates[navWork->numCandidates];
	candidate->firstPoint = navWork->numPoints;
	candidate->road[0] = arrival->road;
	candidate->road[1] = startRoad;
	candidate->along[0] = arrival->along;

	NavAddWayPoint(&centre);

	// go back until the first road
	node = arrival->node;

	do
	{
		NavGetNodePoint(node, &point);
		NavAddWayPoint(&point);

		prevNode = NavGetPrevNode(node);

		if (prevNode == -1)
			return;

		node = prevNode;
	} while (NavGetNodeType(node) != NAV_GROUND_ROAD);

	// and start from the middle of it
	NavGetNodePoint(node, &side);
	NavAddWayPoint(&side);
	NavProjectOnRoad(&navRoads[startRoad], side.x, side.z, &along);

	if (navWork->failed || !NavCheckRoadSide(startRoad, along, &side, &startCentre))
	{
		navWork->numPoints = candidate->firstPoint;
		return;
	}

	NavAddWayPoint(&startCentre);

	candidate->along[1] = along;
	candidate->numPoints = NavStraightenWay(&navWork->points[candidate->firstPoint], navWork->numPoints - candidate->firstPoint);
	navWork->numPoints = candidate->firstPoint + candidate->numPoints;

	NavGetWayCost(candidate, &navWork->points[candidate->firstPoint]);

	navWork->numCandidates++;
}

static void NavStartFrom(int road, float along, float maxCost)
{
	NAV_PLACE place;

	place.road = road;
	place.along = along;
	place.junction = NULL;
	NavPointOnRoad(&navRoads[road], along, &place.x, &place.z);

	NavSearch(&place, maxCost, 0.0f);
}

static int NavCompareArrivals(const void* a, const void* b)
{
	const NAV_ARRIVAL* first = (const NAV_ARRIVAL*)a;
	const NAV_ARRIVAL* second = (const NAV_ARRIVAL*)b;

	if (first->cost != second->cost)
		return first->cost - second->cost;

	return first->node - second->node;
}

// it could be almost the same to come to another place on this road and then follow the road
static int NavIsBestArrival(int index)
{
	NAV_ARRIVAL* arrival;
	NAV_ARRIVAL* other;
	int i;

	arrival = &navWork->arrivals[index];

	for (i = 0; i < index; i++)
	{
		other = &navWork->arrivals[i];

		if (other->node != -1 && other->road == arrival->road &&
			other->cost + fabsf(other->along - arrival->along) < arrival->cost + NAV_MIN_SAVING * 0.5f)
			return 0;
	}

	return 1;
}

static void NavFindCandidates(void)
{
	NAV_ARRIVAL* arrival;
	float along;
	int road, i, j, count, progress, lastProgress;

	lastProgress = 0;

	for (road = 0; road < navNumRoads && !navWork->failed; road++)
	{
		if (!navRoads[road].linked)
			continue;

		progress = road * 8 / navNumRoads;

		if (progress != lastProgress)
		{
			lastProgress = progress;
			ShowLoading();
		}

		count = (int)NavMax(1.0f, navRoads[road].length / NAV_PLACE_STEP);

		for (i = 0; i < count; i++)
		{
			along = navRoads[road].length * (i + 0.5f) / count;

			if (!NavSearchOffRoad(road, along))
				continue;

			NavStartFrom(road, along, NAV_MAX_WAY + NAV_MIN_SAVING);

			qsort(navWork->arrivals, navWork->numArrivals, sizeof(NAV_ARRIVAL), NavCompareArrivals);

			for (j = 0; j < navWork->numArrivals; j++)
			{
				arrival = &navWork->arrivals[j];

				if (NavIsBestArrival(j) && NavIsUseful(road, along, arrival->road, arrival->along, arrival->cost))
					NavAddCandidate(road, arrival);
				else
					arrival->node = -1;
			}
		}
	}
}

static int NavCompareCandidates(const void* a, const void* b)
{
	const NAV_CANDIDATE* first = (const NAV_CANDIDATE*)a;
	const NAV_CANDIDATE* second = (const NAV_CANDIDATE*)b;

	if (first->cost != second->cost)
		return first->cost < second->cost ? -1 : 1;

	return first->firstPoint - second->firstPoint;
}

// same test as in bcollided2d
static int NavIsCarTouchingBox(NAV_BOX* box, float x, float z, float sn, float cs, int height)
{
	float dx, dz, dot, cross;

	if (box->top <= height + NAV_CAR_BOTTOM || box->bottom >= height + NAV_CAR_TOP)
		return 0;

	dx = x - box->x;
	dz = z - box->z;

	if (dx * dx + dz * dz > box->radius * box->radius)
		return 0;

	dot = fabsf(sn * box->sn + cs * box->cs);
	cross = fabsf(sn * box->cs - cs * box->sn);

	return fabsf(dx * sn + dz * cs) <= NAV_CAR_LENGTH + box->sizeZ * dot + box->sizeX * cross &&
		fabsf(dx * cs - dz * sn) <= NAV_CAR_WIDTH + box->sizeZ * cross + box->sizeX * dot &&
		fabsf(dx * box->sn + dz * box->cs) <= box->sizeZ + NAV_CAR_LENGTH * dot + NAV_CAR_WIDTH * cross &&
		fabsf(dx * box->cs - dz * box->sn) <= box->sizeX + NAV_CAR_LENGTH * cross + NAV_CAR_WIDTH * dot;
}

// follows the ground like the game does it. Returns 0 if the car can't get there
static int NavFollowGround(float x, float z, int maxStep, int* height)
{
	NAV_GROUND ground;
	NAV_REGION* region;
	int index;

	region = NavGetCell(NavWorldToCell(x, units_across_halved), NavWorldToCell(z, units_down_halved), &index);

	if (!region || !NavReadGroundAt(region->roadMap, (int)x, (int)z, *height, &ground))
		return 0;

	if (abs(ground.height - *height) > maxStep || NavGetGroundType(ground.surface) == NAV_GROUND_BAD)
		return 0;

	*height = ground.height;

	return 1;
}

static int NavIsCarTouching(int numNear, float x, float z, float sn, float cs, int height)
{
	int i;

	for (i = 0; i < numNear; i++)
	{
		if (NavIsCarTouchingBox(&navWork->boxes[navWork->nearBoxes[i]], x, z, sn, cs, height))
			return 1;
	}

	return 0;
}

// the grid knows only the distance to the middle of the car, so drive the whole car along the way
static int NavCheckCar(NAV_WAY_POINT* points, int count, int direction)
{
	NAV_BOX* box;
	NAV_WAY_POINT* from;
	NAV_WAY_POINT* to;
	float minX, maxX, minZ, maxZ, radius, dx, dz, length, x, z, angle, lastAngle, turn;
	int i, j, steps, height, numNear, first;

	minX = maxX = points[0].x;
	minZ = maxZ = points[0].z;

	for (i = 1; i < count; i++)
	{
		minX = NavMin(minX, points[i].x);
		maxX = NavMax(maxX, points[i].x);
		minZ = NavMin(minZ, points[i].z);
		maxZ = NavMax(maxZ, points[i].z);
	}

	numNear = 0;

	for (i = 0; i < navWork->numBoxes; i++)
	{
		box = &navWork->boxes[i];
		radius = box->radius;

		if (box->x < minX - radius || box->x > maxX + radius || box->z < minZ - radius || box->z > maxZ + radius)
			continue;

		if (numNear == NAV_MAX_NEAR_BOXES)
			return 0;

		navWork->nearBoxes[numNear++] = i;
	}

	from = &points[direction == 1 ? 0 : count - 1];
	height = from->height;
	first = 1;
	lastAngle = 0.0f;

	for (i = 1; i < count; i++, from = to)
	{
		to = from + direction;
		length = NavDistance(from->x, from->z, to->x, to->z);

		if (length < 1.0f)
			continue;

		dx = (to->x - from->x) / length;
		dz = (to->z - from->z) / length;
		steps = (int)(length / NAV_CAR_STEP) + 1;

		for (j = 0; j <= steps; j++)
		{
			x = from->x + dx * length * j / steps;
			z = from->z + dz * length * j / steps;

			// first height is from the middle of the grid cell
			if (!NavFollowGround(x, z, first && j == 0 ? NAV_MAX_DIAGONAL_STEP : NAV_MAX_CAR_STEP, &height))
				return 0;

			if (NavIsCarTouching(numNear, x, z, dx, dz, height))
				return 0;
		}

		angle = atan2f(dx, dz);

		if (!first)
		{
			// turn on the previous corner
			turn = atan2f(sinf(angle - lastAngle), cosf(angle - lastAngle));

			for (j = 1; j < NAV_CORNER_STEPS; j++)
			{
				if (NavIsCarTouching(numNear, from->x, from->z, sinf(lastAngle + turn * j / NAV_CORNER_STEPS),
					cosf(lastAngle + turn * j / NAV_CORNER_STEPS), from->height))
					return 0;
			}
		}

		lastAngle = angle;
		first = 0;
	}

	return 1;
}

// takes shortcuts one by one, from the shortest, if they are still useful after adding the previous ones
static void NavChooseShortcuts(void)
{
	NAV_CANDIDATE* candidate;
	NAV_SHORTCUT* shortcut;
	NAV_WAY_POINT* points;
	int i, j, count;

	qsort(navWork->candidates, navWork->numCandidates, sizeof(NAV_CANDIDATE), NavCompareCandidates);

	navShortcutPoints = (NAV_SHORTCUT_POINT*)malloc((navWork->numPoints + 1) * sizeof(NAV_SHORTCUT_POINT));

	if (!navShortcutPoints)
	{
		navWork->failed = 1;
		return;
	}

	for (i = 0; i < navWork->numCandidates && navNumShortcuts < NAV_MAX_SHORTCUTS; i++)
	{
		candidate = &navWork->candidates[i];

		NavStartFrom(candidate->road[0], candidate->along[0], candidate->cost + NAV_MIN_SAVING * 2.0f);

		if (!NavIsUseful(candidate->road[0], candidate->along[0], candidate->road[1], candidate->along[1], candidate->cost))
			continue;

		points = &navWork->points[candidate->firstPoint];
		count = candidate->numPoints;

		if (!NavCheckCar(points, count, 1) || !NavCheckCar(points, count, -1))
			continue;

		shortcut = &navShortcuts[navNumShortcuts];

		for (j = 0; j < 2; j++)
		{
			shortcut->road[j] = candidate->road[j];
			shortcut->along[j] = candidate->along[j];
		}

		shortcut->length = candidate->length;
		shortcut->firstPoint = navNumShortcutPoints;
		shortcut->numPoints = count;

		for (j = 0; j < count; j++)
		{
			navShortcutPoints[navNumShortcutPoints].x = points[j].x;
			navShortcutPoints[navNumShortcutPoints].z = points[j].z;
			navNumShortcutPoints++;
		}

		if (!NavLinkShortcut(shortcut, &navShortcutPoints[shortcut->firstPoint]))
			break;

		navNumShortcuts++;
	}
}

static void NavClearShortcuts(void)
{
	free(navShortcutPoints);

	navShortcutPoints = NULL;
	navNumShortcutPoints = 0;
	navNumShortcuts = 0;
}

static int NavAreShortcutsNeeded(void)
{
	return gNavigator && gNavigatorOffRoad && !gDemoLevel;
}

int AreShortcutsMissing(void)
{
	return NavAreShortcutsNeeded() && !navShortcutsLoaded;
}

// returns 0 if it was not possible to do it
static int NavFindShortcuts(void)
{
	int i, found;

	navWork = (NAV_WORK*)calloc(1, sizeof(NAV_WORK));

	if (!navWork)
	{
		printWarning("Navigator: not enough memory for shortcuts\n");
		return 0;
	}

	for (i = 0; i < NAV_WINDOW_NODES; i++)
		navWork->cost[i] = INT_MAX;

	if (NavLoadGround())
	{
		NavLoadObjects();

		if (!navWork->failed)
			NavFindCandidates();

		if (!navWork->failed)
			NavChooseShortcuts();
	}
	else
	{
		navWork->failed = 1;
	}

	found = !navWork->failed;

	if (!found)
	{
		printWarning("Navigator: not enough memory for shortcuts\n");
		NavClearShortcuts();
	}

	for (i = 0; i < NAV_MAX_REGIONS; i++)
		free(navWork->regions[i]);

	for (i = 0; i < NAV_MAX_AREAS; i++)
		free(navWork->areaModels[i]);

	free(navWork->boxes);
	free(navWork->candidates);
	free(navWork->points);
	free(navWork);

	navWork = NULL;

	return found;
}

//-----------------------------------------------------------------------------
// Shortcuts file

static u_int NavHash(u_int hash, const void* data, int size)
{
	const u_char* bytes;
	u_int value;

	bytes = (const u_char*)data;

	for (; size >= 4; size -= 4, bytes += 4)
	{
		memcpy(&value, bytes, 4);
		hash = (hash ^ value) * 16777619;
		hash ^= hash >> 15;
	}

	for (; size > 0; size--)
		hash = (hash ^ *bytes++) * 16777619;

	return hash;
}

// changes if anything used to find the shortcuts is different
static u_int NavHashMap(void)
{
	DRIVER2_STRAIGHT straight;
	MODEL* model;
	char* block;
	u_int hash;
	int i;

	hash = NavHash(2166136261u, navMapData, navMapDataSize);
	hash = NavHash(hash, cell_objects, num_straddlers * sizeof(PACKED_CELL_OBJECT));

	for (i = 0; i < NumDriver2Straights; i++)
	{
		straight = Driver2StraightsPtr[i];
		straight.AILanes = 0;		// depends on gDisableChicagoBridges
		straight.packing = 0;
		hash = NavHash(hash, &straight.Midx, 2 * sizeof(int));
		hash = NavHash(hash, &straight.length, 9 * sizeof(short));
	}

	hash = NavHash(hash, Driver2CurvesPtr, NumDriver2Curves * sizeof(DRIVER2_CURVE));
	hash = NavHash(hash, Driver2JunctionsPtr, NumDriver2Junctions * sizeof(DRIVER2_JUNCTION));

	for (i = 0; i < MAX_MODEL_SLOTS; i++)
	{
		if (!NavIsPermanentModel(i))
			continue;

		model = modelpointers[i];

		hash = NavHash(hash, model, 3 * sizeof(short));

		if (model->instance_number == -1 && model->collision_block > 0)
		{
			block = (char*)model + model->collision_block;
			hash = NavHash(hash, block, sizeof(int) + *(int*)block * sizeof(COLLISION_PACKET));
		}
	}

	return hash;
}

static u_int NavHashShortcuts(void)
{
	u_int hash;

	hash = NavHash(2166136261u, navShortcuts, navNumShortcuts * sizeof(NAV_SHORTCUT));

	return NavHash(hash, navShortcutPoints, navNumShortcutPoints * sizeof(NAV_SHORTCUT_POINT));
}

// every level file has its own shortcuts, the name is like NAVCACHE\NCHICAGO.NAV
static void NavGetFileName(char* fileName, int size)
{
	static const char* prefixes[] = { "", "N", "M", "MN" };		// see CITYTYPE
	char city[32];
	const char* name;
	char* dot;

	name = strrchr(LevelFiles[GameLevel], '\\');
	name = name ? name + 1 : LevelFiles[GameLevel];

	snprintf(city, sizeof(city), "%s", name);

	dot = strrchr(city, '.');

	if (dot)
		*dot = 0;

	snprintf(fileName, size, "%sNAVCACHE\\%s%s.NAV", gDataFolder, prefixes[GetCityType()], city);
	FS_FixPathSlashes(fileName);
}

static int NavCheckShortcuts(void)
{
	NAV_SHORTCUT* shortcut;
	int i, j;

	for (i = 0; i < navNumShortcuts; i++)
	{
		shortcut = &navShortcuts[i];

		if (shortcut->numPoints < 2 || shortcut->firstPoint < 0 || shortcut->numPoints > navNumShortcutPoints - shortcut->firstPoint)
			return 0;

		for (j = 0; j < 2; j++)
		{
			if (shortcut->road[j] < 0 || shortcut->road[j] >= navNumRoads)
				return 0;
		}
	}

	return 1;
}

static int NavReadFile(const char* fileName, u_int mapHash)
{
	NAV_FILE_HEADER header;
	FILE* fp;
	int valid;

	fp = fopen(fileName, "rb");

	if (!fp)
		return 0;

	valid = fread(&header, sizeof(header), 1, fp) == 1 &&
		header.magic == NAV_FILE_MAGIC && header.version == NAV_FILE_VERSION && header.mapHash == mapHash &&
		header.numShortcuts >= 0 && header.numShortcuts <= NAV_MAX_SHORTCUTS &&
		header.numPoints >= 0 && header.numPoints <= 0x100000;

	if (valid)
	{
		navShortcutPoints = (NAV_SHORTCUT_POINT*)malloc((header.numPoints + 1) * sizeof(NAV_SHORTCUT_POINT));

		valid = navShortcutPoints != NULL &&
			(int)fread(navShortcuts, sizeof(NAV_SHORTCUT), header.numShortcuts, fp) == header.numShortcuts &&
			(int)fread(navShortcutPoints, sizeof(NAV_SHORTCUT_POINT), header.numPoints, fp) == header.numPoints;

		if (valid)
		{
			navNumShortcuts = header.numShortcuts;
			navNumShortcutPoints = header.numPoints;

			valid = NavHashShortcuts() == header.dataHash && NavCheckShortcuts();
		}

		if (!valid)
			NavClearShortcuts();
	}

	fclose(fp);

	return valid;
}

static void NavWriteFile(const char* fileName, u_int mapHash)
{
	NAV_FILE_HEADER header;
	char folder[64];
	FILE* fp;
	int written;

	snprintf(folder, sizeof(folder), "%sNAVCACHE", gDataFolder);
	FS_FixPathSlashes(folder);
	_mkdir(folder);

	fp = fopen(fileName, "wb");

	if (!fp)
	{
		printWarning("Navigator: can't save shortcuts to '%s'\n", fileName);
		return;
	}

	header.magic = NAV_FILE_MAGIC;
	header.version = NAV_FILE_VERSION;
	header.mapHash = mapHash;
	header.dataHash = NavHashShortcuts();
	header.numShortcuts = navNumShortcuts;
	header.numPoints = navNumShortcutPoints;

	written = fwrite(&header, sizeof(header), 1, fp) == 1 &&
		(int)fwrite(navShortcuts, sizeof(NAV_SHORTCUT), navNumShortcuts, fp) == navNumShortcuts &&
		(int)fwrite(navShortcutPoints, sizeof(NAV_SHORTCUT_POINT), navNumShortcutPoints, fp) == navNumShortcutPoints;

	fclose(fp);

	// broken file is not a problem, it will be found again
	if (!written)
		printWarning("Navigator: can't save shortcuts to '%s'\n", fileName);
}

void NavigatorLoadShortcuts(void)
{
	char fileName[80];
	u_int mapHash;

	NavClearShortcuts();
	navShortcutsLoaded = 0;

	if (!NavAreShortcutsNeeded())
		return;

	// don't try again if it fails
	navShortcutsLoaded = 1;

	// size of the map is hardcoded in sdGetCell too
	if (MAP_REGION_SIZE * MAP_CELL_SIZE != NAV_REGION_UNITS || regions_across * regions_down > NAV_MAX_REGIONS ||
		(units_across_halved | units_down_halved) & (NAV_REGION_UNITS - 1))
	{
		printWarning("Navigator: unsupported map size, no shortcuts\n");
		return;
	}

	navMapDataSize = citylumps[GameLevel][CITYLUMP_SPOOL].y / CDSECTOR_SIZE * CDSECTOR_SIZE;

	if (navMapDataSize <= 0)
		return;

	navMapData = (char*)calloc(1, navMapDataSize);

	if (!navMapData)
	{
		printWarning("Navigator: not enough memory for shortcuts\n");
		return;
	}

	if (NavBuildGraph())
	{
		loadsectors(navMapData, citylumps[GameLevel][CITYLUMP_SPOOL].x / CDSECTOR_SIZE, navMapDataSize / CDSECTOR_SIZE);

		mapHash = NavHashMap();
		NavGetFileName(fileName, sizeof(fileName));

		if (!NavReadFile(fileName, mapHash) && NavFindShortcuts())
			NavWriteFile(fileName, mapHash);

		printInfo("Navigator: %d shortcuts\n", navNumShortcuts);
	}

	free(navMapData);
	navMapData = NULL;
}

#endif // FEAT_NAVIGATOR
