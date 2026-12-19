/*
 * Wolfenstein: Enemy Territory GPL Source Code
 * Copyright (C) 1999-2010 id Software LLC, a ZeniMax Media company.
 *
 * ET: Legacy
 * Copyright (C) 2012-2024 ET:Legacy team <mail@etlegacy.com>
 *
 * This file is part of ET: Legacy - http://www.etlegacy.com
 *
 * ET: Legacy is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * ET: Legacy is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with ET: Legacy. If not, see <http://www.gnu.org/licenses/>.
 *
 * In addition, Wolfenstein: Enemy Territory GPL Source Code is also
 * subject to certain additional terms. You should have received a copy
 * of these additional terms immediately following the terms and conditions
 * of the GNU General Public License which accompanied the source code.
 * If not, please request a copy in writing from id Software at the address below.
 *
 * id Software LLC, c/o ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.
 */
/**
 * @file g_timerun.c
 * @brief Timeruns: routes defined per map in timeruns/<mapname>.json.
 *
 * A run has a teleport spot, one or more start zones, checkpoints that must
 * be reached in order and one or more finish zones. Zones are axis aligned
 * boxes and can be shared by several runs, as can teleport spots.
 *
 * Players pick a run with /straferun <number>, which teleports them to its
 * spot; /straferuns lists them. The client is told about the run with
 * sj_select, sj_zone, sj_start, sj_checkpoint, sj_finish and sj_cancel
 * server commands, for its HUD timer and markers.
 *
 * The timer starts when the player enters a start zone. Each user command's
 * movement is swept against the zones, so a fast player can't skip a zone
 * between two server frames, and times are interpolated to the moment of
 * crossing.
 */

#include "g_local.h"
#include "json.h"

#define TR_MAX_TELEPORTS   64
#define TR_MAX_ZONES       256
#define TR_MAX_RUNS        64
#define TR_MAX_RUN_ZONES   8   ///< start or finish zones of one run
#define TR_MAX_CHECKPOINTS 32
#define TR_MAX_ID          64
#define TR_MIN_ZONE_SIZE   30  ///< smallest zone width, so lagging fast players don't miss it

typedef struct
{
	char id[TR_MAX_ID];
	vec3_t origin;
	float yaw;
} trTeleport_t;

typedef struct
{
	char id[TR_MAX_ID];
	vec3_t mins;
	vec3_t maxs;
} trZone_t;

typedef struct
{
	int number;                            ///< what players type to select it
	char name[MAX_QPATH];
	int teleport;                          ///< index into tr.teleports
	int starts[TR_MAX_RUN_ZONES];          ///< indexes into tr.zones
	int numStarts;
	int checkpoints[TR_MAX_CHECKPOINTS];
	int numCheckpoints;
	int finishes[TR_MAX_RUN_ZONES];
	int numFinishes;
} trRun_t;

/**
 * @brief A player's best complete run of one route, for the diffs
 */
typedef struct
{
	float time;                            ///< ms, 0 if none yet
	float splits[TR_MAX_CHECKPOINTS];      ///< checkpoint times of that run
} trBest_t;

typedef struct
{
	int run;                               ///< selected run, index into tr.runs, -1 for none
	qboolean running;
	double startTime;                      ///< in command time, ms
	int nextCheckpoint;
	double checkpointTimes[TR_MAX_CHECKPOINTS]; ///< since the start, ms

	qboolean hasLast;                      ///< lastOrigin/lastCommandTime are valid
	vec3_t lastOrigin;
	int lastCommandTime;
	int lastTeleportBit;

	trBest_t best[TR_MAX_RUNS];            ///< this connection only, until bests are saved

	qboolean hasSave;                      ///< /straferun_save position, this map and connection
	vec3_t saveOrigin;
	vec3_t saveAngles;
} trClient_t;

static struct
{
	trTeleport_t teleports[TR_MAX_TELEPORTS];
	int numTeleports;
	trZone_t zones[TR_MAX_ZONES];
	int numZones;
	trRun_t runs[TR_MAX_RUNS];
	int numRuns;

	trClient_t clients[MAX_CLIENTS];
} tr;

/**
 * @brief Formats a time in ms as m:ss.mmm
 */
static const char *G_Timerun_FormatTime(double ms)
{
	int t = (int)(ms + 0.5);

	return va("%d:%02d.%03d", t / 60000, (t / 1000) % 60, t % 1000);
}

/**
 * @brief Formats the difference to the best run's time as a colored
 * +s.mmm (red, slower), -s.mmm (green, faster) or white when equal to the ms
 */
static const char *G_Timerun_FormatDiff(double diff)
{
	int d = (int)floor(diff + 0.5);
	int a = abs(d);

	if (a >= 60000)
	{
		return va("%s%c%d:%02d.%03d", d > 0 ? "^1" : "^2", d > 0 ? '+' : '-', a / 60000, (a / 1000) % 60, a % 1000);
	}

	return va("%s%c%d.%03d", d > 0 ? "^1" : d < 0 ? "^2" : "^7", d > 0 ? '+' : d < 0 ? '-' : ' ', a / 1000, a % 1000);
}

/**
 * @brief Reads a JSON array of 3 numbers
 */
static qboolean G_Timerun_ReadVec3(cJSON *object, const char *name, vec3_t out)
{
	cJSON *arr = cJSON_GetObjectItemCaseSensitive(object, name);
	int   i;

	if (!cJSON_IsArray(arr) || cJSON_GetArraySize(arr) != 3)
	{
		return qfalse;
	}

	for (i = 0; i < 3; i++)
	{
		cJSON *item = cJSON_GetArrayItem(arr, i);

		if (!cJSON_IsNumber(item))
		{
			return qfalse;
		}
		out[i] = (float)item->valuedouble;
	}

	return qtrue;
}

static int G_Timerun_FindTeleport(const char *id)
{
	int i;

	for (i = 0; i < tr.numTeleports; i++)
	{
		if (!Q_stricmp(tr.teleports[i].id, id))
		{
			return i;
		}
	}
	return -1;
}

static int G_Timerun_FindZone(const char *id)
{
	int i;

	for (i = 0; i < tr.numZones; i++)
	{
		if (!Q_stricmp(tr.zones[i].id, id))
		{
			return i;
		}
	}
	return -1;
}

/**
 * @brief Reads a JSON array of zone ids into zone indexes
 * @return number of zones read, or -1 on an unknown id or too many zones
 */
static int G_Timerun_ReadZoneList(cJSON *object, const char *name, int *out, int max, const char *runName)
{
	cJSON *arr = cJSON_GetObjectItemCaseSensitive(object, name);
	cJSON *item;
	int   count = 0;

	if (!arr)
	{
		return 0;
	}

	if (!cJSON_IsArray(arr))
	{
		G_Printf(S_COLOR_YELLOW "timerun: run '%s': '%s' isn't an array\n", runName, name);
		return -1;
	}

	cJSON_ArrayForEach(item, arr)
	{
		int zone;

		if (!cJSON_IsString(item) || (zone = G_Timerun_FindZone(item->valuestring)) < 0)
		{
			G_Printf(S_COLOR_YELLOW "timerun: run '%s': unknown zone in '%s'\n", runName, name);
			return -1;
		}

		if (count >= max)
		{
			G_Printf(S_COLOR_YELLOW "timerun: run '%s': more than %d entries in '%s'\n", runName, max, name);
			return -1;
		}

		out[count++] = zone;
	}

	return count;
}

/**
 * @brief Loads timeruns/<mapname>.json. Anything invalid is skipped with a
 * warning rather than guessed.
 */
void G_Timerun_Init(void)
{
	char  path[MAX_QPATH];
	cJSON *root, *arr, *item;
	int   i;

	Com_Memset(&tr, 0, sizeof(tr));
	for (i = 0; i < MAX_CLIENTS; i++)
	{
		tr.clients[i].run = -1;
	}

	Com_sprintf(path, sizeof(path), "timeruns/%s.json", level.rawmapname);
	root = Q_FSReadJsonFrom(path);
	if (!root)
	{
		G_DPrintf("timerun: no %s\n", path);
		return;
	}

	arr = cJSON_GetObjectItemCaseSensitive(root, "teleports");
	cJSON_ArrayForEach(item, arr)
	{
		trTeleport_t *t = &tr.teleports[tr.numTeleports];
		char         *id = Q_ReadStringValueJson(item, "id");

		if (tr.numTeleports >= TR_MAX_TELEPORTS)
		{
			G_Printf(S_COLOR_YELLOW "timerun: more than %d teleports, the rest are ignored\n", TR_MAX_TELEPORTS);
			break;
		}

		if (!id || !G_Timerun_ReadVec3(item, "origin", t->origin))
		{
			G_Printf(S_COLOR_YELLOW "timerun: teleport without id or origin [x, y, z] skipped\n");
			continue;
		}

		Q_strncpyz(t->id, id, sizeof(t->id));
		t->yaw = Q_ReadFloatValueJson(item, "yaw");
		tr.numTeleports++;
	}

	arr = cJSON_GetObjectItemCaseSensitive(root, "zones");
	cJSON_ArrayForEach(item, arr)
	{
		trZone_t *z  = &tr.zones[tr.numZones];
		char     *id = Q_ReadStringValueJson(item, "id");
		vec3_t   a, b;
		int      k;

		if (tr.numZones >= TR_MAX_ZONES)
		{
			G_Printf(S_COLOR_YELLOW "timerun: more than %d zones, the rest are ignored\n", TR_MAX_ZONES);
			break;
		}

		if (!id || !G_Timerun_ReadVec3(item, "mins", a) || !G_Timerun_ReadVec3(item, "maxs", b))
		{
			G_Printf(S_COLOR_YELLOW "timerun: zone without id, mins or maxs skipped\n");
			continue;
		}

		// accept the corners in any order
		for (k = 0; k < 3; k++)
		{
			z->mins[k] = MIN(a[k], b[k]);
			z->maxs[k] = MAX(a[k], b[k]);

			if (z->maxs[k] - z->mins[k] < TR_MIN_ZONE_SIZE)
			{
				break;
			}
		}

		if (k < 3)
		{
			G_Printf(S_COLOR_YELLOW "timerun: zone '%s' is thinner than %d units, skipped\n", id, TR_MIN_ZONE_SIZE);
			continue;
		}

		Q_strncpyz(z->id, id, sizeof(z->id));
		tr.numZones++;
	}

	arr = cJSON_GetObjectItemCaseSensitive(root, "runs");
	cJSON_ArrayForEach(item, arr)
	{
		trRun_t *r = &tr.runs[tr.numRuns];
		char    *name = Q_ReadStringValueJson(item, "name");
		char    *teleport = Q_ReadStringValueJson(item, "teleport");

		if (tr.numRuns >= TR_MAX_RUNS)
		{
			G_Printf(S_COLOR_YELLOW "timerun: more than %d runs, the rest are ignored\n", TR_MAX_RUNS);
			break;
		}

		Com_Memset(r, 0, sizeof(*r));
		Q_strncpyz(r->name, name ? name : "unnamed", sizeof(r->name));
		r->number = Q_ReadIntValueJsonEx(item, "number", tr.numRuns + 1);

		if (!teleport || (r->teleport = G_Timerun_FindTeleport(teleport)) < 0)
		{
			G_Printf(S_COLOR_YELLOW "timerun: run '%s' has no known teleport, skipped\n", r->name);
			continue;
		}

		r->numStarts      = G_Timerun_ReadZoneList(item, "start", r->starts, TR_MAX_RUN_ZONES, r->name);
		r->numCheckpoints = G_Timerun_ReadZoneList(item, "checkpoints", r->checkpoints, TR_MAX_CHECKPOINTS, r->name);
		r->numFinishes    = G_Timerun_ReadZoneList(item, "finish", r->finishes, TR_MAX_RUN_ZONES, r->name);

		if (r->numStarts < 1 || r->numCheckpoints < 0 || r->numFinishes < 1)
		{
			G_Printf(S_COLOR_YELLOW "timerun: run '%s' needs 1 or more start and finish zones, skipped\n", r->name);
			continue;
		}

		for (i = 0; i < tr.numRuns; i++)
		{
			if (tr.runs[i].number == r->number)
			{
				break;
			}
		}
		if (i < tr.numRuns)
		{
			G_Printf(S_COLOR_YELLOW "timerun: run '%s' reuses number %d, skipped\n", r->name, r->number);
			continue;
		}

		tr.numRuns++;
	}

	cJSON_Delete(root);

	G_Printf("timerun: %d runs, %d zones, %d teleports loaded from %s\n", tr.numRuns, tr.numZones, tr.numTeleports, path);
}

/**
 * @brief Where a moving box first touches a zone.
 *
 * The player's box moving from start to end is the same as its origin
 * moving through the zone grown by the box (slab method).
 * @param[out] frac 0..1 along the move where they first touch, 0 if
 *             already touching at the start
 * @return qtrue if they touch anywhere along the move
 */
static qboolean G_Timerun_SweepZone(const trZone_t *zone, const vec3_t start, const vec3_t end,
                                    const vec3_t mins, const vec3_t maxs, float *frac)
{
	float tmin = 0, tmax = 1;
	int   i;

	for (i = 0; i < 3; i++)
	{
		float lo = zone->mins[i] - maxs[i];
		float hi = zone->maxs[i] - mins[i];
		float d  = end[i] - start[i];

		if (d == 0)
		{
			if (start[i] < lo || start[i] > hi)
			{
				return qfalse;
			}
		}
		else
		{
			float t1 = (lo - start[i]) / d;
			float t2 = (hi - start[i]) / d;

			if (t1 > t2)
			{
				float tmp = t1;

				t1 = t2;
				t2 = tmp;
			}

			tmin = MAX(tmin, t1);
			tmax = MIN(tmax, t2);

			if (tmin > tmax)
			{
				return qfalse;
			}
		}
	}

	*frac = tmin;
	return qtrue;
}

/**
 * @brief Whether the box at the point touches the zone
 */
static qboolean G_Timerun_InZone(const trZone_t *zone, const vec3_t point, const vec3_t mins, const vec3_t maxs)
{
	float frac;

	return G_Timerun_SweepZone(zone, point, point, mins, maxs, &frac);
}

/**
 * @brief Stops the client's run, telling them why
 */
static void G_Timerun_Cancel(gentity_t *ent, const char *reason)
{
	trClient_t *tc = &tr.clients[ent - g_entities];

	if (!tc->running)
	{
		return;
	}

	tc->running = qfalse;
	trap_SendServerCommand(ent - g_entities, "sj_cancel");
	trap_SendServerCommand(ent - g_entities, va("cpm \"^3Run cancelled: %s\n\"", reason));
}

/**
 * @brief Forget the client's movement and stop its run
 * @param[in] ent
 * @param[in] reason told to the player if a run was active; NULL on
 *            disconnect, which also forgets the selected run
 */
void G_Timerun_ClientReset(gentity_t *ent, const char *reason)
{
	trClient_t *tc = &tr.clients[ent - g_entities];

	if (reason)
	{
		G_Timerun_Cancel(ent, reason);
	}
	else
	{
		tc->run     = -1;
		tc->hasSave = qfalse;
		Com_Memset(tc->best, 0, sizeof(tc->best));
	}

	tc->running = qfalse;
	tc->hasLast = qfalse;
}

/**
 * @brief Checks the movement of one user command against the selected run's
 * zones. Called from ClientThink_real() after pmove and triggers.
 */
void G_Timerun_ClientThink(gentity_t *ent)
{
	gclient_t     *client = ent->client;
	trClient_t    *tc     = &tr.clients[ent - g_entities];
	playerState_t *ps     = &client->ps;
	trRun_t       *run;
	trBest_t      *best;
	vec3_t        start;
	int           startTime, teleportBit = ps->eFlags & EF_TELEPORT_BIT;
	float         frac, minFrac;
	double        time;
	int           i, k;

	if (tc->run < 0 || client->sess.sessionTeam == TEAM_SPECTATOR)
	{
		tc->hasLast = qfalse;
		return;
	}

	if (ps->pm_type == PM_DEAD || ps->stats[STAT_HEALTH] <= 0 || (ps->pm_flags & PMF_LIMBO))
	{
		G_Timerun_ClientReset(ent, "died");
		return;
	}

	// teleported (trigger_teleport, setviewpos, ...): don't sweep the jump
	if (!tc->hasLast || teleportBit != tc->lastTeleportBit || ps->commandTime <= tc->lastCommandTime)
	{
		tc->hasLast         = qtrue;
		tc->lastTeleportBit = teleportBit;
		tc->lastCommandTime = ps->commandTime;
		VectorCopy(ps->origin, tc->lastOrigin);
		return;
	}

	run  = &tr.runs[tc->run];
	best = &tc->best[tc->run];
	VectorCopy(tc->lastOrigin, start);
	startTime = tc->lastCommandTime;

	tc->lastCommandTime = ps->commandTime;
	VectorCopy(ps->origin, tc->lastOrigin);

	if (!tc->running)
	{
		// the timer starts on entering a start zone, so being inside
		// already at the start of the move doesn't count
		for (i = 0; i < run->numStarts; i++)
		{
			trZone_t *zone = &tr.zones[run->starts[i]];

			if (!G_Timerun_InZone(zone, start, ent->r.mins, ent->r.maxs)
			    && G_Timerun_SweepZone(zone, start, ps->origin, ent->r.mins, ent->r.maxs, &frac))
			{
				tc->running        = qtrue;
				tc->startTime      = startTime + frac * (ps->commandTime - startTime);
				tc->nextCheckpoint = 0;
				trap_SendServerCommand(ent - g_entities, va("sj_start %.3f", tc->startTime));
				trap_SendServerCommand(ent - g_entities, va("cpm \"^7Run ^3%d. %s^7 started\n\"", run->number, run->name));
				break;
			}
		}
		return;
	}

	// checkpoints in order; touching one ahead of the next one does nothing.
	// One move can pass several, each later along it than the one before.
	minFrac = 0;
	while (tc->nextCheckpoint < run->numCheckpoints
	       && G_Timerun_SweepZone(&tr.zones[run->checkpoints[tc->nextCheckpoint]], start, ps->origin, ent->r.mins, ent->r.maxs, &frac))
	{
		minFrac = MAX(minFrac, frac);
		time    = startTime + minFrac * (ps->commandTime - startTime) - tc->startTime;

		tc->checkpointTimes[tc->nextCheckpoint] = time;

		// compared with the same checkpoint of the best run
		if (best->time > 0)
		{
			double diff = time - best->splits[tc->nextCheckpoint];

			trap_SendServerCommand(ent - g_entities, va("sj_checkpoint %d %d %.3f %.3f", tc->nextCheckpoint + 1, run->numCheckpoints, time, diff));
			trap_SendServerCommand(ent - g_entities, va("cpm \"^7Checkpoint %d/%d: ^3%s %s\n\"", tc->nextCheckpoint + 1, run->numCheckpoints, G_Timerun_FormatTime(time), G_Timerun_FormatDiff(diff)));
		}
		else
		{
			trap_SendServerCommand(ent - g_entities, va("sj_checkpoint %d %d %.3f -", tc->nextCheckpoint + 1, run->numCheckpoints, time));
			trap_SendServerCommand(ent - g_entities, va("cpm \"^7Checkpoint %d/%d: ^3%s\n\"", tc->nextCheckpoint + 1, run->numCheckpoints, G_Timerun_FormatTime(time)));
		}

		tc->nextCheckpoint++;
	}

	if (tc->nextCheckpoint < run->numCheckpoints)
	{
		return;
	}

	for (i = 0; i < run->numFinishes; i++)
	{
		if (G_Timerun_SweepZone(&tr.zones[run->finishes[i]], start, ps->origin, ent->r.mins, ent->r.maxs, &frac))
		{
			const char *t;

			time        = startTime + MAX(frac, minFrac) * (ps->commandTime - startTime) - tc->startTime;
			tc->running = qfalse;
			t           = G_Timerun_FormatTime(time);

			if (best->time > 0)
			{
				double     diff = time - best->time;
				const char *d   = G_Timerun_FormatDiff(diff);

				trap_SendServerCommand(ent - g_entities, va("sj_finish %.3f %.3f", time, diff));
				trap_SendServerCommand(ent - g_entities, va("cp \"^2Finished ^7%d. %s\n^3%s %s\"", run->number, run->name, t, d));
				trap_SendServerCommand(ent - g_entities, va("print \"^2Finished ^7%d. %s in ^3%s %s\n\"", run->number, run->name, t, d));
			}
			else
			{
				trap_SendServerCommand(ent - g_entities, va("sj_finish %.3f -", time));
				trap_SendServerCommand(ent - g_entities, va("cp \"^2Finished ^7%d. %s\n^3%s\"", run->number, run->name, t));
				trap_SendServerCommand(ent - g_entities, va("print \"^2Finished ^7%d. %s in ^3%s\n\"", run->number, run->name, t));
			}

			// a new best: its splits become the ones to beat
			if (best->time <= 0 || time < best->time)
			{
				if (best->time > 0)
				{
					trap_SendServerCommand(ent - g_entities, "cpm \"^2New personal best!\n\"");
				}

				best->time = time;
				for (k = 0; k < run->numCheckpoints; k++)
				{
					best->splits[k] = tc->checkpointTimes[k];
				}
			}
			break;
		}
	}
}

/**
 * @brief Sends the zones of a run to its client, after sj_select, for the
 * markers and debug boxes: sj_zone <s|c|f> <mins> <maxs>, checkpoints in order
 */
static void G_Timerun_SendZones(int clientNum, const trRun_t *run)
{
	const int  *lists[3] = { run->starts, run->checkpoints, run->finishes };
	const int  counts[3] = { run->numStarts, run->numCheckpoints, run->numFinishes };
	const char roles[3]  = { 's', 'c', 'f' };
	int        l, i;

	for (l = 0; l < 3; l++)
	{
		for (i = 0; i < counts[l]; i++)
		{
			const trZone_t *z = &tr.zones[lists[l][i]];

			trap_SendServerCommand(clientNum, va("sj_zone %c %.0f %.0f %.0f %.0f %.0f %.0f", roles[l],
			                                     z->mins[0], z->mins[1], z->mins[2], z->maxs[0], z->maxs[1], z->maxs[2]));
		}
	}
}

/**
 * @brief /straferuns: lists the runs of the map
 */
void Cmd_Straferuns_f(gentity_t *ent, unsigned int dwCommand, int value)
{
	int clientNum = ent - g_entities;
	int i;

	if (!tr.numRuns)
	{
		trap_SendServerCommand(clientNum, "print \"No strafe runs on this map.\n\"");
		return;
	}

	trap_SendServerCommand(clientNum, va("print \"^7Strafe runs on %s (select with ^3/straferun <number>^7):\n\"", level.rawmapname));

	for (i = 0; i < tr.numRuns; i++)
	{
		float best = tr.clients[clientNum].best[i].time;

		trap_SendServerCommand(clientNum, va("print \"^3%3d^7. %s%s%s\n\"", tr.runs[i].number, tr.runs[i].name,
		                                     best > 0 ? va("  ^7best ^3%s", G_Timerun_FormatTime(best)) : "",
		                                     tr.clients[clientNum].run == i ? " ^2(selected)" : ""));
	}
}

/**
 * @brief Puts a spectator on allies with their last class and weapons, or
 * the class's defaults, like /team b would
 * @return qtrue if they are on allies and alive afterwards
 */
static qboolean G_Timerun_JoinAllies(gentity_t *ent)
{
	gclient_t *client     = ent->client;
	int       playerType  = client->sess.playerType;
	weapon_t  w           = client->sess.playerWeapon;
	weapon_t  w2          = client->sess.playerWeapon2;

	if (playerType < PC_SOLDIER || playerType > PC_COVERTOPS)
	{
		playerType = PC_SOLDIER;
	}

	if (!IS_VALID_WEAPON(w))
	{
		w = GetPlayerClassesData(TEAM_ALLIES, playerType)->classPrimaryWeapons[0].weapon;
	}
	else if (GetWeaponTableData(w)->team != TEAM_ALLIES && GetWeaponTableData(w)->weapEquiv)
	{
		w = GetWeaponTableData(w)->weapEquiv;
	}

	if (!IS_VALID_WEAPON(w2))
	{
		w2 = BG_GetBestSecondaryWeapon(playerType, TEAM_ALLIES, w, client->sess.skill);
	}
	else if (GetWeaponTableData(w2)->team != TEAM_ALLIES && GetWeaponTableData(w2)->weapEquiv)
	{
		w2 = GetWeaponTableData(w2)->weapEquiv;
	}

	client->sess.latchPlayerType = playerType;

	SetTeam(ent, "b", qtrue, w, w2, qtrue);

	return client->sess.sessionTeam == TEAM_ALLIES && client->ps.pm_type != PM_DEAD && !(client->ps.pm_flags & PMF_LIMBO);
}

/**
 * @brief Before teleporting to a run or a saved position: spectators are
 * put on allies (spawning right away, ClientBegin), the dead are refused
 * @return qtrue if the player can be teleported
 */
static qboolean G_Timerun_ReadyToTeleport(gentity_t *ent)
{
	gclient_t *client   = ent->client;
	int       clientNum = ent - g_entities;

	if (client->sess.sessionTeam == TEAM_SPECTATOR)
	{
		if (client->sess.shoutcaster)
		{
			trap_SendServerCommand(clientNum, "print \"Shoutcasters can't do strafe runs.\n\"");
			return qfalse;
		}

		if (!G_Timerun_JoinAllies(ent))
		{
			trap_SendServerCommand(clientNum, "print \"Couldn't join a team for the strafe run.\n\"");
			return qfalse;
		}
	}

	if (client->ps.pm_type == PM_DEAD || client->ps.stats[STAT_HEALTH] <= 0 || (client->ps.pm_flags & PMF_LIMBO))
	{
		trap_SendServerCommand(clientNum, "print \"You can't do that while dead.\n\"");
		return qfalse;
	}

	return qtrue;
}

/**
 * @brief Teleports standing still, with full health and stamina, so every
 * attempt starts the same way
 */
static void G_Timerun_Teleport(gentity_t *ent, const vec3_t origin, const vec3_t angles)
{
	gclient_t *client = ent->client;

	TeleportPlayer(ent, origin, angles);

	VectorClear(client->ps.velocity);
	client->ps.stats[STAT_HEALTH]     = ent->health = client->ps.stats[STAT_MAX_HEALTH];
	client->ps.stats[STAT_SPRINTTIME] = (int)SPRINTTIME;
	client->pmext.sprintTime          = (int)SPRINTTIME;
}

/**
 * @brief /straferun_save: remembers the position and view, not during a run
 */
void Cmd_StraferunSave_f(gentity_t *ent, unsigned int dwCommand, int value)
{
	gclient_t  *client   = ent->client;
	int        clientNum = ent - g_entities;
	trClient_t *tc       = &tr.clients[clientNum];

	if (client->sess.sessionTeam == TEAM_SPECTATOR)
	{
		trap_SendServerCommand(clientNum, "print \"Join a team or select a run to save a position.\n\"");
		return;
	}

	if (client->ps.pm_type == PM_DEAD || client->ps.stats[STAT_HEALTH] <= 0 || (client->ps.pm_flags & PMF_LIMBO))
	{
		trap_SendServerCommand(clientNum, "print \"You can't save while dead.\n\"");
		return;
	}

	if (tc->running)
	{
		trap_SendServerCommand(clientNum, "cpm \"^3You can't save during a run\n\"");
		return;
	}

	VectorCopy(client->ps.origin, tc->saveOrigin);
	VectorCopy(client->ps.viewangles, tc->saveAngles);
	tc->hasSave = qtrue;

	trap_SendServerCommand(clientNum, "cpm \"^7Position saved\n\"");
}

/**
 * @brief /straferun_load: back to the saved position and view, standing
 * still with full health and stamina; cancels the active run but keeps the
 * selected one
 */
void Cmd_StraferunLoad_f(gentity_t *ent, unsigned int dwCommand, int value)
{
	int        clientNum = ent - g_entities;
	trClient_t *tc       = &tr.clients[clientNum];

	if (!tc->hasSave)
	{
		trap_SendServerCommand(clientNum, "print \"No saved position, see /straferun_save\n\"");
		return;
	}

	if (!G_Timerun_ReadyToTeleport(ent))
	{
		return;
	}

	// a reset, not only a cancel, so the run's zones aren't swept from where we were
	G_Timerun_ClientReset(ent, "position loaded");
	G_Timerun_Teleport(ent, tc->saveOrigin, tc->saveAngles);
}

/**
 * @brief /straferun <number>: selects a run and teleports to its spot, with
 * no speed, full health and full stamina, so every attempt starts the same
 */
void Cmd_Straferun_f(gentity_t *ent, unsigned int dwCommand, int value)
{
	int          clientNum = ent - g_entities;
	char         arg[MAX_TOKEN_CHARS];
	trTeleport_t *t;
	vec3_t       angles;
	int          number, i;

	if (trap_Argc() < 2)
	{
		trap_SendServerCommand(clientNum, "print \"usage: straferun <number>, see /straferuns\n\"");
		return;
	}

	trap_Argv(1, arg, sizeof(arg));
	number = Q_atoi(arg);

	for (i = 0; i < tr.numRuns; i++)
	{
		if (tr.runs[i].number == number)
		{
			break;
		}
	}

	if (!arg[0] || !Q_isnumeric(arg[0]) || i == tr.numRuns)
	{
		trap_SendServerCommand(clientNum, va("print \"No strafe run %s on this map, see /straferuns\n\"", arg));
		return;
	}

	if (!G_Timerun_ReadyToTeleport(ent))
	{
		return;
	}

	G_Timerun_ClientReset(ent, "new run selected");
	tr.clients[clientNum].run = i;

	t = &tr.teleports[tr.runs[i].teleport];
	VectorSet(angles, 0, t->yaw, 0);
	G_Timerun_Teleport(ent, t->origin, angles);

	trap_SendServerCommand(clientNum, va("sj_select %d \"%s\"", tr.runs[i].number, tr.runs[i].name));
	G_Timerun_SendZones(clientNum, &tr.runs[i]);
	trap_SendServerCommand(clientNum, va("cpm \"^7Run ^3%d. %s^7 selected: enter the start zone\n\"", tr.runs[i].number, tr.runs[i].name));
}
