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
 * @file cg_strafejump.c
 * @brief Strafe jumping training helpers: jump speeds.
 */

#include "cg_local.h"

#define JUMPSPEEDS_STORED 32 ///< jumps remembered
#define JUMPSPEEDS_SHOWN  6  ///< jumps drawn by the HUD component

typedef struct
{
	int speeds[JUMPSPEEDS_STORED]; ///< ring buffer, horizontal speed at each jump
	int count;                     ///< jumps recorded since the last reset

	int lastJumpTime;              ///< ps.jumpTime of the last jump seen
	int spawnCount;
	int team;
	int clientNum;
} strafeJumpData_t;

static strafeJumpData_t sj;

/**
 * @brief Forget the recorded jumps
 */
static void CG_ResetJumpSpeeds(void)
{
	sj.count = 0;
}

/**
 * @brief Console command resetjumpspeeds
 */
void CG_ResetJumpSpeeds_f(void)
{
	CG_ResetJumpSpeeds();
}

/**
 * @brief Records the speed of each jump of the local player.
 *
 * etlegacy has no jump event and doesn't send playerState_t.jumpTime over
 * the network, but the client's own prediction sets it. When a snapshot
 * arrives, prediction restarts from the snapshot's state, where jumpTime
 * is 0, and runs the same commands again, so a jump comes back with the
 * same jumpTime: a new jump is a non-zero jumpTime that differs from the
 * last one seen. Stopping prone also sets jumpTime, but leaves the player
 * on the ground, so only airborne players count.
 *
 * Must run after CG_PredictPlayerState().
 */
void CG_StrafeJump_Frame(void)
{
	playerState_t *ps = &cg.predictedPlayerState;

	if (!cg.snap)
	{
		return;
	}

	// a different player (spectating, following), team or a new life
	// starts a fresh list
	if (ps->clientNum != sj.clientNum || ps->persistant[PERS_TEAM] != sj.team
	    || ps->persistant[PERS_SPAWN_COUNT] != sj.spawnCount)
	{
		sj.clientNum    = ps->clientNum;
		sj.team         = ps->persistant[PERS_TEAM];
		sj.spawnCount   = ps->persistant[PERS_SPAWN_COUNT];
		sj.lastJumpTime = ps->jumpTime;
		CG_ResetJumpSpeeds();
	}

	// jumpTime is only predicted for our own player
	if (cg.demoPlayback || (cg.snap->ps.pm_flags & PMF_FOLLOW) || ps->pm_type != PM_NORMAL)
	{
		return;
	}

	if (!ps->jumpTime || ps->jumpTime == sj.lastJumpTime)
	{
		return;
	}

	sj.lastJumpTime = ps->jumpTime;

	if (ps->groundEntityNum != ENTITYNUM_NONE)
	{
		return;
	}

	sj.speeds[sj.count % JUMPSPEEDS_STORED] = (int)(sqrt(ps->velocity[0] * ps->velocity[0] + ps->velocity[1] * ps->velocity[1]) + 0.5f);
	sj.count++;
}

/**
 * @brief HUD component: the last jump speeds, oldest first, each one green
 * when faster than the jump before it and red when slower.
 * Style 1 hides the "Jump speeds" label, style 2 turns the colors off.
 * @param[in] comp
 */
void CG_DrawJumpSpeeds(hudComponent_t *comp)
{
	char text[256];
	int  first, i;

	text[0] = '\0';

	if (!(comp->style & 1))
	{
		Q_strcat(text, sizeof(text), "Jump speeds");
	}

	first = MAX(0, sj.count - JUMPSPEEDS_SHOWN);

	for (i = first; i < sj.count; i++)
	{
		int        speed = sj.speeds[i % JUMPSPEEDS_STORED];
		const char *color = "";

		if (!(comp->style & 2) && i > 0 && i > sj.count - JUMPSPEEDS_STORED)
		{
			int prev = sj.speeds[(i - 1) % JUMPSPEEDS_STORED];

			if (speed > prev)
			{
				color = S_COLOR_GREEN;
			}
			else if (speed < prev)
			{
				color = S_COLOR_RED;
			}
		}

		Q_strcat(text, sizeof(text), va("%s%s%d", text[0] ? "\n" : "", color, speed));
	}

	if (!text[0])
	{
		return;
	}

	CG_DrawCompMultilineText(comp, text, comp->colorMain, comp->alignText, comp->styleText, &cgs.media.limboFont1);
}
