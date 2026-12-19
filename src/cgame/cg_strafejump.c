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
 * @brief Strafe jumping training helpers: jump speeds, strafe accuracy, the
 * strafe run timer and the run's markers in the world.
 */

#include "cg_local.h"

#define JUMPSPEEDS_STORED 32 ///< jumps remembered
#define JUMPSPEEDS_SHOWN  6  ///< jumps drawn by the HUD component

#define SA_MAX_FRAMETIME   50     ///< longer gaps between scored frames (ms) aren't scored
#define SA_AIRACCELERATE   1.0f   ///< pm_airaccelerate in bg_pmove.c
#define SA_ACCELERATE      10.0f  ///< pm_accelerate in bg_pmove.c
#define SA_FRICTION        6.0f   ///< pm_friction
#define SA_STOPSPEED       100.0f ///< pm_stopspeed
#define SA_PRONESPEEDSCALE 0.21f  ///< pm_proneSpeedScale
#define SA_SAMPLES         720    ///< directions tried per frame
#define SA_TOLERANCE       0.1f   ///< a frame within 10 % of the best one's speed change is good
#define SA_HISTORY          512   ///< scored frames remembered, over a second even at high fps, to split accuracy at server times

/**
 * @brief Strafe accuracy score of a span of frames
 */
typedef struct
{
	double score;  ///< 1 per good frame, 0.5 per frame that gained speed in a worse way
	int frames;
} strafeAccuracy_t;

typedef struct
{
	int speeds[JUMPSPEEDS_STORED];     ///< ring buffer, horizontal speed at each jump
	float accuracy[JUMPSPEEDS_STORED]; ///< strafe accuracy of the movement since the jump before, -1 if none
	int count;                         ///< jumps recorded since the last reset

	int lastJumpTime;                  ///< ps.jumpTime of the last jump seen
	int spawnCount;
	int team;
	int clientNum;

	strafeAccuracy_t total;            ///< since the last reset, for the strafeaccuracy component
	strafeAccuracy_t sinceJump;        ///< since the last jump, stored with the next one
	strafeAccuracy_t segment;          ///< since the run's start or last checkpoint, see CG_StrafeRunCloseSegment
	struct
	{
		int time;                      ///< commandTime at the end of the frame
		float points;
	} history[SA_HISTORY];             ///< the last scored frames, ring buffer
	int historyCount;                  ///< frames ever added, the next slot is historyCount % SA_HISTORY
	int lastCommandTime;               ///< the last physics frame scored
	vec2_t lastVelocity;               ///< horizontal velocity after that frame, i.e. before the next one
	qboolean lastOnGround;             ///< whether the player stood on the ground after that frame
} strafeJumpData_t;

static strafeJumpData_t sj;

/**
 * @brief Score and frames of the remembered frames that ended after a time
 */
static strafeAccuracy_t CG_StrafeAccuracySince(int time)
{
	strafeAccuracy_t acc = { 0, 0 };
	int              n   = MIN(sj.historyCount, SA_HISTORY);
	int              i;

	for (i = 1; i <= n; i++)
	{
		int slot = (sj.historyCount - i) % SA_HISTORY;

		if (sj.history[slot].time <= time)
		{
			break; // older frames only from here
		}

		acc.score += sj.history[slot].points;
		acc.frames++;
	}

	return acc;
}

#define SR_MAX_SPLITS       32    ///< checkpoints, TR_MAX_CHECKPOINTS in g_timerun.c
#define SR_MAX_ENDS         8     ///< start or finish zones, TR_MAX_RUN_ZONES in g_timerun.c
#define SR_MARKER_HEIGHT    48.f  ///< diamond center above the floor of its zone
#define SR_MARKER_HALF_H    14.f  ///< diamond half height
#define SR_MARKER_HALF_W    9.f   ///< diamond half width

/**
 * @brief A zone of the selected run
 */
typedef struct
{
	vec3_t mins, maxs;
	vec3_t marker; ///< where its diamond floats
} srZone_t;
#define SR_CHECKPOINT_SCALE 0.8f  ///< checkpoint lines are drawn this much smaller than the timer

typedef enum
{
	SR_NONE,     ///< no run selected
	SR_READY,    ///< selected, waiting for the start zone
	SR_RUNNING,
	SR_FINISHED,
} strafeRunState_t;

/**
 * @brief The selected strafe run, as the server reports it
 */
static struct
{
	strafeRunState_t state;
	int number;
	char name[MAX_QPATH];
	double startTime; ///< command time of the start, ms
	double time;      ///< final time, ms
	char splits[SR_MAX_SPLITS][48]; ///< "cpN: time diff" of each checkpoint reached, only the diff colored
	float splitAccuracy[SR_MAX_SPLITS]; ///< strafe accuracy from the previous checkpoint (or start) to this one, -1 if none
	int numSplits;
	float finishAccuracy;             ///< from the last checkpoint (or start) to the finish, -1 if none
	char finishDiff[32];              ///< the finish's diff to the best run, colored; empty if none
	const char *finishColor;          ///< of the finish time: green faster than the best, red slower, else white

	srZone_t starts[SR_MAX_ENDS];
	int numStarts;
	srZone_t checkpoints[SR_MAX_SPLITS];
	int numCheckpoints;
	srZone_t finishes[SR_MAX_ENDS];
	int numFinishes;
} sr;

static qhandle_t   srMarkerShader;
static sfxHandle_t srStartSound;
static sfxHandle_t srCheckpointSound; ///< also at the finish

static const vec4_t srStartColor      = { 1.f, 1.f, 1.f, 0.8f };
static const vec4_t srCheckpointColor = { 0.25f, 0.5f, 1.f, 0.8f };
static const vec4_t srFinishColor     = { 0.2f, 1.f, 0.2f, 0.8f };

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
 * @brief Forget the strafe accuracy since the last reset
 */
static void CG_ResetStrafeAccuracy(void)
{
	Com_Memset(&sj.total, 0, sizeof(sj.total));
}

/**
 * @brief Console command straferun_debug: toggles the selected run's zone
 * boxes (cg_strafeRunDebug)
 */
void CG_StrafeRunDebug_f(void)
{
	trap_Cvar_Set("cg_strafeRunDebug", cg_strafeRunDebug.integer ? "0" : "1");
	// the vmCvar updates next frame, so it still holds the old value here
	CG_Printf("Strafe run zone boxes %s\n", cg_strafeRunDebug.integer ? "off" : "on");
}

/**
 * @brief Console command resetstrafeaccuracy
 */
void CG_ResetStrafeAccuracy_f(void)
{
	CG_ResetStrafeAccuracy();
}

static qboolean saDebug; ///< print every scored frame, see strafeaccuracy_debug

/**
 * @brief Console command strafeaccuracy_debug: toggles printing every scored
 * frame (temporary, to check the scoring)
 */
void CG_StrafeAccuracyDebug_f(void)
{
	saDebug = !saDebug;
	CG_Printf("Strafe accuracy debug %s\n", saDebug ? "on" : "off");
}

/**
 * @return the accuracy in percent, or -1 when no frame was scored
 */
static float CG_StrafeAccuracyPercent(const strafeAccuracy_t *acc)
{
	return acc->frames ? (float)(100.0 * acc->score / acc->frames) : -1.f;
}

/**
 * @brief Copy of PM_CmdScale() in bg_pmove.c. Its sprint check reads the
 * stamina pmove keeps in STAT_SPRINTTIME, so an empty stamina bar gives the
 * run speed, just as in pmove.
 */
static float CG_StrafeCmdScale(const playerState_t *ps, const usercmd_t *cmd)
{
	int   max;
	float total, scale;

	max = abs(cmd->forwardmove);
	if (abs(cmd->rightmove) > max)
	{
		max = abs(cmd->rightmove);
	}
	if (abs(cmd->upmove) > max)
	{
		max = abs(cmd->upmove);
	}
	if (!max)
	{
		return 0;
	}

	total = sqrt(cmd->forwardmove * cmd->forwardmove + cmd->rightmove * cmd->rightmove + cmd->upmove * cmd->upmove);
	scale = (float)ps->speed * max / (127.0f * total);

	if ((cmd->buttons & BUTTON_SPRINT) && ps->stats[STAT_SPRINTTIME] > 50)
	{
		scale *= ps->sprintSpeedScale;
	}
	else
	{
		scale *= ps->runSpeedScale;
	}

	if (GetWeaponTableData(ps->weapon)->skillBased == SK_HEAVY_WEAPONS && !CHECKBITWISE(GetWeaponTableData(ps->weapon)->type, WEAPON_TYPE_MORTAR | WEAPON_TYPE_SET))
	{
		int *skill = cgs.clientinfo[ps->clientNum].skill;

		if (ps->weapon == WP_FLAMETHROWER)
		{
			if (!(BG_IsSkillAvailable(skill, SK_HEAVY_WEAPONS, SK_SOLDIER_DEXTERITY)) || (cmd->buttons & BUTTON_ATTACK))
			{
				scale *= 0.7f;
			}
		}
		else if (BG_IsSkillAvailable(skill, SK_HEAVY_WEAPONS, SK_SOLDIER_DEXTERITY))
		{
			scale *= 0.75f;
		}
		else
		{
			scale *= 0.5f;
		}
	}

	return scale;
}

/**
 * @brief Speed after one frame of pmove on flat ground or in the air:
 * PM_Friction on the ground, then PM_Accelerate. With g_fixedphysics (the
 * default) pmove doesn't round the velocity, so neither does this.
 * @param[in] vel horizontal velocity before the frame
 * @param[in] dx
 * @param[in] dy direction of the acceleration, a unit vector
 * @param[in] wishspeed
 * @param[in] accel speed the acceleration adds per frame at most
 * @param[in] onGround whether friction applies
 * @param[in] frametime in seconds
 */
static float CG_StrafeFrameSpeed(const vec2_t vel, float dx, float dy, float wishspeed, float accel, qboolean onGround, float frametime)
{
	float vx = vel[0], vy = vel[1];
	float speed = sqrt(vx * vx + vy * vy);
	float add;

	if (onGround)
	{
		if (speed < 1)
		{
			vx = vy = 0;
		}
		else
		{
			float control  = speed < SA_STOPSPEED ? SA_STOPSPEED : speed;
			float newspeed = MAX(speed - control * SA_FRICTION * frametime, 0) / speed;

			vx *= newspeed;
			vy *= newspeed;
		}
	}

	add = wishspeed - (vx * dx + vy * dy);
	if (add > 0)
	{
		float a = MIN(accel, add);

		vx += a * dx;
		vy += a * dy;
	}

	return sqrt(vx * vx + vy * vy);
}

/**
 * @brief Points for a frame, in the air or on the ground.
 *
 * Simulates the frame for the direction the keys and view point to, and for
 * every direction in steps of 0.5 degrees with the best wish speed the keys
 * allow. A frame within 10 % of the best one's speed change is good; one
 * that still gains speed scores half. So in the air the view has to stay
 * close to the optimal angle, and holding jump (which lowers the wish speed)
 * costs points. Running straight at full speed on the ground scores 0: a
 * strafe angle of about 20 degrees keeps gaining speed (the circle-jump
 * effect).
 * @param[in] ps
 * @param[in] vel horizontal velocity before the frame
 * @param[in] frametime in seconds
 * @param[in] wishvel direction the keys and view point to
 * @param[in] wishspeed the frame's wish speed
 * @param[in] bestWishspeed the wish speed without the handicaps the player
 *            can drop at will (holding jump in the air)
 * @param[in] speed horizontal speed before the frame
 * @param[in] velAngle direction of vel, in radians
 * @param[in] onGround
 * @param[out] actualOut speed after the frame as the player chose it
 * @param[out] bestOut speed after the best frame
 */
static double CG_StrafeFramePoints(const playerState_t *ps, const vec2_t vel, float frametime, const vec2_t wishvel, float wishspeed, float bestWishspeed,
                                   float speed, float velAngle, qboolean onGround, float *actualOut, float *bestOut)
{
	float  scale   = (onGround ? SA_ACCELERATE : SA_AIRACCELERATE) * frametime;
	float  wishlen = sqrt(wishvel[0] * wishvel[0] + wishvel[1] * wishvel[1]);
	float  actual, best, tolerance;
	double dx, dy, stepCos, stepSin;
	int    i;

	// variable friction for AI's, as in PM_Accelerate (on the ground only)
	if (onGround && ps->friction > 0)
	{
		scale /= ps->friction;
	}

	*actualOut = *bestOut = speed;

	if (wishlen <= 0)
	{
		return 0;
	}

	actual = CG_StrafeFrameSpeed(vel, wishvel[0] / wishlen, wishvel[1] / wishlen, wishspeed, scale * wishspeed, onGround, frametime);
	best   = actual;

	// every direction, starting at the velocity's. The direction is turned
	// step by step rather than with sin and cos per sample: compilers turn
	// such a loop into glibc's vector math (libmvec), which old Linux
	// systems lack.
	dx      = cos(velAngle);
	dy      = sin(velAngle);
	stepCos = cos(2. * M_PI / SA_SAMPLES);
	stepSin = sin(2. * M_PI / SA_SAMPLES);

	for (i = 0; i < SA_SAMPLES; i++)
	{
		float  s = CG_StrafeFrameSpeed(vel, (float)dx, (float)dy, bestWishspeed, scale * bestWishspeed, onGround, frametime);
		double nx;

		if (s > best)
		{
			best = s;
		}

		nx = dx * stepCos - dy * stepSin;
		dy = dx * stepSin + dy * stepCos;
		dx = nx;
	}

	*actualOut = actual;
	*bestOut   = best;

	// when every direction loses speed (on the ground above what it
	// sustains, e.g. just landed), the tolerance applies to the smallest loss
	tolerance = SA_TOLERANCE * fabs(best - speed);

	if (actual >= best - tolerance)
	{
		return 1;
	}

	return actual > speed ? 0.5 : 0;
}

/**
 * @brief Scores one physics frame of strafing, in the air or on the
 * ground: the newest command (keys and view) against the velocity before
 * it, i.e. the predicted velocity of the frame before. Judging it against
 * the velocity after it would be wrong by the turn the frame itself made,
 * which in the air at speed is about the width of the good window.
 */
static void CG_UpdateStrafeAccuracy(const playerState_t *ps)
{
	usercmd_t cmd;
	vec3_t    forward, right, point;
	vec2_t    wishvel, vel;
	float     wishspeed, bestWishspeed, speed, velAngle, actual, best, frametime;
	qboolean  onGround;
	double    points;
	int       msec;

	// once per physics frame
	if (ps->commandTime == sj.lastCommandTime)
	{
		return;
	}

	// the state before this frame is the one after the frame before
	msec     = ps->commandTime - sj.lastCommandTime;
	vel[0]   = sj.lastVelocity[0];
	vel[1]   = sj.lastVelocity[1];
	onGround = sj.lastOnGround;

	sj.lastCommandTime = ps->commandTime;
	sj.lastVelocity[0] = ps->velocity[0];
	sj.lastVelocity[1] = ps->velocity[1];
	sj.lastOnGround    = ps->groundEntityNum != ENTITYNUM_NONE;

	// several frames at once (e.g. a dropped client frame, a new life)
	// or going back in time: no single frame to judge
	if (msec <= 0 || msec > SA_MAX_FRAMETIME)
	{
		return;
	}
	frametime = msec * 0.001f;

	trap_GetUserCmd(trap_GetCurrentCmdNumber(), &cmd);

	// not strafing
	if (!cmd.forwardmove && !cmd.rightmove)
	{
		return;
	}

	if ((ps->pm_flags & PMF_LADDER) || !ps->speed)
	{
		return;
	}

	// on the ground: skip jump frames (pmove does an air move for them) and
	// knockback (no friction, air acceleration)
	if (onGround && (cmd.upmove > 0 || (ps->pm_flags & PMF_TIME_KNOCKBACK)))
	{
		return;
	}

	if (BG_PlayerMounted(ps->eFlags) || (GetWeaponTableData(ps->weapon)->type & WEAPON_TYPE_SET))
	{
		return;
	}

	// swimming (pmove's waterlevel 2 and up)
	VectorCopy(ps->origin, point);
	point[2] += ps->mins[2] + (ps->viewheight - ps->mins[2]) * 0.5f;
	if (CG_PointContents(point, ps->clientNum) & MASK_WATER)
	{
		return;
	}

	AngleVectors(ps->viewangles, forward, right, NULL);
	forward[2] = 0;
	right[2]   = 0;
	VectorNormalize(forward);
	VectorNormalize(right);

	wishvel[0] = forward[0] * cmd.forwardmove + right[0] * cmd.rightmove;
	wishvel[1] = forward[1] * cmd.forwardmove + right[1] * cmd.rightmove;
	wishspeed  = CG_StrafeCmdScale(ps, &cmd) * sqrt(wishvel[0] * wishvel[0] + wishvel[1] * wishvel[1]);

	speed    = sqrt(vel[0] * vel[0] + vel[1] * vel[1]);
	velAngle = atan2(vel[1], vel[0]);

	if (onGround)
	{
		// the speed caps of PM_WalkMove
		if (ps->eFlags & EF_PRONE)
		{
			wishspeed = MIN(wishspeed, ps->speed * SA_PRONESPEEDSCALE);
		}
		else if (ps->pm_flags & PMF_DUCKED)
		{
			wishspeed = MIN(wishspeed, ps->speed * ps->crouchSpeedScale);
		}

		bestWishspeed = wishspeed;
	}
	else
	{
		// the best frame doesn't hold jump or crouch in the air, which lower
		// the wish speed (PM_CmdScale counts upmove)
		usercmd_t noUp = cmd;

		noUp.upmove   = 0;
		bestWishspeed = CG_StrafeCmdScale(ps, &noUp) * sqrt(wishvel[0] * wishvel[0] + wishvel[1] * wishvel[1]);
	}

	points = CG_StrafeFramePoints(ps, vel, frametime, wishvel, wishspeed, bestWishspeed, speed, velAngle, onGround, &actual, &best);

	if (saDebug)
	{
		CG_Printf("sa %s %dms f%d r%d u%d ws %.0f best ws %.0f speed %.1f gain %.3f best gain %.3f -> %.1f\n",
		          onGround ? "ground" : "air", msec, cmd.forwardmove, cmd.rightmove, cmd.upmove,
		          wishspeed, bestWishspeed, speed, actual - speed, best - speed, points);
	}

	sj.total.score += points;
	sj.total.frames++;
	sj.sinceJump.score += points;
	sj.sinceJump.frames++;
	sj.segment.score += points;
	sj.segment.frames++;
	sj.history[sj.historyCount % SA_HISTORY].time   = ps->commandTime;
	sj.history[sj.historyCount % SA_HISTORY].points = points;
	sj.historyCount++;
}

/**
 * @brief Records the speed of each jump of the local player, and scores
 * its strafing.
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
	// starts afresh
	if (ps->clientNum != sj.clientNum || ps->persistant[PERS_TEAM] != sj.team
	    || ps->persistant[PERS_SPAWN_COUNT] != sj.spawnCount)
	{
		sj.clientNum    = ps->clientNum;
		sj.team         = ps->persistant[PERS_TEAM];
		sj.spawnCount   = ps->persistant[PERS_SPAWN_COUNT];
		sj.lastJumpTime = ps->jumpTime;
		CG_ResetJumpSpeeds();
		CG_ResetStrafeAccuracy();
		Com_Memset(&sj.sinceJump, 0, sizeof(sj.sinceJump));
	}

	// jumpTime and the user commands are only ours
	if (cg.demoPlayback || (cg.snap->ps.pm_flags & PMF_FOLLOW) || ps->pm_type != PM_NORMAL)
	{
		return;
	}

	if (ps->jumpTime && ps->jumpTime != sj.lastJumpTime)
	{
		sj.lastJumpTime = ps->jumpTime;

		if (ps->groundEntityNum == ENTITYNUM_NONE)
		{
			int i = sj.count % JUMPSPEEDS_STORED;

			sj.speeds[i]   = (int)(sqrt(ps->velocity[0] * ps->velocity[0] + ps->velocity[1] * ps->velocity[1]) + 0.5f);
			sj.accuracy[i] = CG_StrafeAccuracyPercent(&sj.sinceJump);
			sj.count++;

			Com_Memset(&sj.sinceJump, 0, sizeof(sj.sinceJump));
		}
	}

	CG_UpdateStrafeAccuracy(ps);
}

/**
 * @brief Color of a jump speed, from the bright part of matplotlib's
 * "plasma" colormap (0.4 to 1): magenta up to 300, then pink, orange and
 * yellow from 450 up. A perceptually uniform map: brightness rises steadily,
 * so speeds stay distinguishable everywhere on the scale.
 * @param[in] speed
 * @param[out] color
 */
static void CG_JumpSpeedColor(int speed, vec4_t color)
{
	static const struct
	{
		float speed;
		vec3_t color;
	} stops[] =
	{
		{ 300, { 0.694f, 0.165f, 0.565f } }, // #b12a90
		{ 325, { 0.800f, 0.278f, 0.471f } }, // #cc4778
		{ 350, { 0.882f, 0.392f, 0.384f } }, // #e16462
		{ 375, { 0.949f, 0.518f, 0.294f } }, // #f2844b
		{ 400, { 0.988f, 0.651f, 0.212f } }, // #fca636
		{ 425, { 0.988f, 0.808f, 0.145f } }, // #fcce25
		{ 450, { 0.941f, 0.976f, 0.129f } }, // #f0f921
	};
	int last = (int)ARRAY_LEN(stops) - 1;
	int i;

	color[3] = 1.f;

	if (speed <= stops[0].speed)
	{
		VectorCopy(stops[0].color, color);
		return;
	}

	if (speed >= stops[last].speed)
	{
		VectorCopy(stops[last].color, color);
		return;
	}

	for (i = 1; speed > stops[i].speed; i++)
	{
	}

	vec3_lerp(stops[i - 1].color, stops[i].color, (speed - stops[i - 1].speed) / (stops[i].speed - stops[i - 1].speed), color);
}

/**
 * @brief HUD component: the last jump speeds, oldest first, colored by
 * speed (see CG_JumpSpeedColor).
 * Style 1 hides the "Jump speeds" label, style 2 turns the colors off,
 * style 4 adds the strafe accuracy of the movement since the jump before
 * (air time and the run-up on the ground), i.e. what produced the speed.
 * @param[in] comp
 */
void CG_DrawJumpSpeeds(hudComponent_t *comp)
{
	char   text[256];
	vec4_t colors[JUMPSPEEDS_SHOWN + 1];
	int    numColors = 0;
	int    first, i;

	text[0] = '\0';

	if (!(comp->style & 1))
	{
		Q_strcat(text, sizeof(text), "Jump speeds");
		Vector4Copy(comp->colorMain, colors[numColors]);
		numColors++;
	}

	first = MAX(0, sj.count - JUMPSPEEDS_SHOWN);

	for (i = first; i < sj.count; i++)
	{
		int        speed     = sj.speeds[i % JUMPSPEEDS_STORED];
		const char *accuracy = "";

		if (comp->style & 2)
		{
			Vector4Copy(comp->colorMain, colors[numColors]);
		}
		else
		{
			CG_JumpSpeedColor(speed, colors[numColors]);
		}
		numColors++;

		if (comp->style & 4)
		{
			float acc = sj.accuracy[i % JUMPSPEEDS_STORED];

			accuracy = acc < 0 ? " -" : va(" %.0f%%", acc);
		}

		Q_strcat(text, sizeof(text), va("%s%d%s", text[0] ? "\n" : "", speed, accuracy));
	}

	if (!text[0])
	{
		return;
	}

	CG_DrawCompMultilineTextColors(comp, text, comp->colorMain, (const vec4_t *)colors, numColors, comp->alignText, comp->styleText, &cgs.media.limboFont1);
}

/**
 * @brief HUD component: strafe accuracy since the last reset (respawn,
 * team change or resetstrafeaccuracy). Style 1 adds the "Accuracy" prefix.
 * @param[in] comp
 */
void CG_DrawStrafeAccuracy(hudComponent_t *comp)
{
	float acc = CG_StrafeAccuracyPercent(&sj.total);
	char  *value;

	value = acc < 0 ? "-" : va("%.1f%%", acc);

	CG_DrawCompText(comp, comp->style & 1 ? va("Accuracy %s", value) : value, comp->colorMain, comp->styleText, &cgs.media.limboFont1);
}

/**
 * @brief Clears everything on (re)initialization of cgame
 */
void CG_StrafeJump_Init(void)
{
	Com_Memset(&sj, 0, sizeof(sj));
	Com_Memset(&sr, 0, sizeof(sr));

	srMarkerShader    = trap_R_RegisterShader("strafejump/marker");
	srStartSound      = trap_S_RegisterSound("sound/menu/filter.wav", qfalse);
	srCheckpointSound = trap_S_RegisterSound("sound/menu/select.wav", qfalse);
}

/**
 * @brief Plays a run sound, unless cg_strafeRunSounds is off
 */
static void CG_StrafeRunSound(sfxHandle_t sfx)
{
	if (cg_strafeRunSounds.integer)
	{
		trap_S_StartLocalSound(sfx, CHAN_LOCAL_SOUND);
	}
}

/**
 * @brief Ends the accuracy segment at a checkpoint or the finish: the
 * frames up to the server's crossing time belong to it, the later ones,
 * scored before the message arrived, to the next segment
 * @param[in] time ms since the run's start
 * @return the segment's accuracy in percent, -1 if no frame was scored
 */
static float CG_StrafeRunCloseSegment(double time)
{
	strafeAccuracy_t after = CG_StrafeAccuracySince((int)floor(sr.startTime + time));
	strafeAccuracy_t closed;

	closed.score  = MAX(0, sj.segment.score - after.score);
	closed.frames = MAX(0, sj.segment.frames - after.frames);
	sj.segment    = after;

	return CG_StrafeAccuracyPercent(&closed);
}

/**
 * @brief Stores a zone of the selected run and places its marker: above
 * the middle of the zone, SR_MARKER_HEIGHT over the floor found inside it,
 * kept inside the zone
 */
static void CG_StrafeRunAddZone(srZone_t *zone, const vec3_t mins, const vec3_t maxs)
{
	trace_t trace;
	vec3_t  top, bottom;

	VectorCopy(mins, zone->mins);
	VectorCopy(maxs, zone->maxs);

	VectorSet(top, (mins[0] + maxs[0]) * .5f, (mins[1] + maxs[1]) * .5f, maxs[2] - 1);
	VectorSet(bottom, top[0], top[1], mins[2]);
	CG_Trace(&trace, top, NULL, NULL, bottom, -1, MASK_PLAYERSOLID);

	VectorCopy(top, zone->marker);

	if (trace.startsolid || trace.allsolid)
	{
		zone->marker[2] = (mins[2] + maxs[2]) * .5f;
	}
	else
	{
		zone->marker[2] = trace.endpos[2] + SR_MARKER_HEIGHT;
	}

	zone->marker[2] = MIN(zone->marker[2], maxs[2] - SR_MARKER_HALF_H);
	zone->marker[2] = MAX(zone->marker[2], mins[2] + SR_MARKER_HALF_H);
}

/**
 * @brief A fresh start for jump speeds and accuracy (run selected or started)
 */
static void CG_StrafeJump_ResetAll(void)
{
	CG_ResetJumpSpeeds();
	CG_ResetStrafeAccuracy();
	Com_Memset(&sj.sinceJump, 0, sizeof(sj.sinceJump));
}

/**
 * @brief Formats a time in ms as m:ss.mmm
 */
static const char *CG_StrafeRunFormatTime(double ms)
{
	int t = (int)(ms + 0.5);

	return va("%d:%02d.%03d", t / 60000, (t / 1000) % 60, t % 1000);
}

/**
 * @brief Formats a diff to the best run sent by the server: red +s.mmm when
 * slower, green -s.mmm when faster, white when equal to the ms
 * @param[in] arg diff in ms, or "-" when there is no best run yet
 */
static const char *CG_StrafeRunFormatDiff(const char *arg)
{
	int d, a;

	if (!arg[0] || (arg[0] == '-' && !arg[1]))
	{
		return "";
	}

	d = (int)floor(Q_atof(arg) + 0.5);
	a = abs(d);

	if (a >= 60000)
	{
		return va("%s%c%d:%02d.%03d", d > 0 ? S_COLOR_RED : S_COLOR_GREEN, d > 0 ? '+' : '-', a / 60000, (a / 1000) % 60, a % 1000);
	}

	return va("%s%c%d.%03d", d > 0 ? S_COLOR_RED : d < 0 ? S_COLOR_GREEN : S_COLOR_WHITE, d > 0 ? '+' : d < 0 ? '-' : ' ', a / 1000, a % 1000);
}

/**
 * @brief Remembers the time a checkpoint was reached, with its colored diff
 * to the best run
 * @param[in] number checkpoint number, from 1
 * @param[in] time ms since the start
 * @param[in] diff diff in ms as sent by the server, or "-"
 */
static void CG_StrafeRunAddSplit(int number, double time, const char *diff)
{
	const char *d       = CG_StrafeRunFormatDiff(diff);
	float      accuracy = CG_StrafeRunCloseSegment(time);

	if (sr.numSplits >= SR_MAX_SPLITS)
	{
		return;
	}

	sr.splitAccuracy[sr.numSplits] = accuracy;
	Com_sprintf(sr.splits[sr.numSplits++], sizeof(sr.splits[0]), "cp%d: %s%s%s", number, CG_StrafeRunFormatTime(time), d[0] ? " " : "", d);
}

/**
 * @brief Clears the splits of the previous attempt
 */
static void CG_StrafeRunClearSplits(void)
{
	sr.numSplits      = 0;
	sr.finishDiff[0]  = '\0';
	sr.finishAccuracy = -1;
}

/**
 * @brief Strafe run events from the server (g_timerun.c)
 * @return qtrue if the command was one of them
 */
qboolean CG_StrafeJump_ServerCommand(const char *cmd)
{
	if (!Q_stricmp(cmd, "sj_select"))
	{
		// sj_select <number> "<name>": selected and teleported
		sr.state  = SR_READY;
		sr.number = Q_atoi(CG_Argv(1));
		CG_StrafeRunClearSplits();
		sr.numStarts      = 0;
		sr.numCheckpoints = 0;
		sr.numFinishes    = 0;
		Q_strncpyz(sr.name, CG_Argv(2), sizeof(sr.name));
		CG_StrafeJump_ResetAll();
		return qtrue;
	}

	if (!Q_stricmp(cmd, "sj_zone"))
	{
		// sj_zone <s|c|f> <mins> <maxs>, after sj_select
		char   role = CG_Argv(1)[0];
		vec3_t mins, maxs;
		int    i;

		for (i = 0; i < 3; i++)
		{
			mins[i] = Q_atof(CG_Argv(2 + i));
			maxs[i] = Q_atof(CG_Argv(5 + i));
		}

		if (role == 's' && sr.numStarts < SR_MAX_ENDS)
		{
			CG_StrafeRunAddZone(&sr.starts[sr.numStarts++], mins, maxs);
		}
		else if (role == 'c' && sr.numCheckpoints < SR_MAX_SPLITS)
		{
			CG_StrafeRunAddZone(&sr.checkpoints[sr.numCheckpoints++], mins, maxs);
		}
		else if (role == 'f' && sr.numFinishes < SR_MAX_ENDS)
		{
			CG_StrafeRunAddZone(&sr.finishes[sr.numFinishes++], mins, maxs);
		}
		return qtrue;
	}

	if (!Q_stricmp(cmd, "sj_start"))
	{
		// sj_start <command time ms>
		sr.state     = SR_RUNNING;
		sr.startTime = Q_atof(CG_Argv(1));
		CG_StrafeRunClearSplits();
		CG_StrafeJump_ResetAll();

		// the message comes a ping late: count the frames since the start
		sj.segment   = CG_StrafeAccuracySince((int)floor(sr.startTime));
		sj.total     = sj.segment;
		sj.sinceJump = sj.segment;

		CG_StrafeRunSound(srStartSound);
		return qtrue;
	}

	if (!Q_stricmp(cmd, "sj_checkpoint"))
	{
		// sj_checkpoint <number> <of> <time ms> <diff ms, or - without a best run>
		int    number = Q_atoi(CG_Argv(1));
		double time   = Q_atof(CG_Argv(3));
		char   diff[32];

		Q_strncpyz(diff, CG_Argv(4), sizeof(diff));
		CG_StrafeRunAddSplit(number, time, diff);
		CG_StrafeRunSound(srCheckpointSound);
		return qtrue;
	}

	if (!Q_stricmp(cmd, "sj_finish"))
	{
		// sj_finish <run time ms> <diff ms, or - without a best run>
		char diff[32];

		sr.state = SR_FINISHED;
		sr.time  = Q_atof(CG_Argv(1));
		Q_strncpyz(diff, CG_Argv(2), sizeof(diff));
		Q_strncpyz(sr.finishDiff, CG_StrafeRunFormatDiff(diff), sizeof(sr.finishDiff));
		sr.finishAccuracy = CG_StrafeRunCloseSegment(sr.time);
		CG_StrafeRunSound(srCheckpointSound);

		// same rounding to the ms as the diff text
		if (!diff[0] || (diff[0] == '-' && !diff[1]))
		{
			sr.finishColor = S_COLOR_WHITE; // no best run yet
		}
		else
		{
			int d = (int)floor(Q_atof(diff) + 0.5);

			sr.finishColor = d < 0 ? S_COLOR_GREEN : d > 0 ? S_COLOR_RED : S_COLOR_WHITE;
		}
		return qtrue;
	}

	if (!Q_stricmp(cmd, "sj_cancel"))
	{
		if (sr.state != SR_NONE)
		{
			sr.state = SR_READY;
		}
		return qtrue;
	}

	return qfalse;
}


/**
 * @brief " 87%" for a segment's strafe accuracy, uncolored, or " -" if none
 */
static const char *CG_StrafeRunFormatAccuracy(float accuracy)
{
	return accuracy < 0 ? S_COLOR_WHITE " -" : va(S_COLOR_WHITE " %.0f%%", accuracy);
}

/**
 * @brief Draws one line of the run timer, aligned like the component
 * @param[in] comp
 * @param[in,out] y top of the line, moved below it
 * @param[in] str
 * @param[in] scale
 */
static void CG_StrafeRunDrawLine(hudComponent_t *comp, float *y, const char *str, float scale)
{
	fontHelper_t *font = &cgs.media.limboFont1;
	float        w     = CG_Text_Width_Ext(str, scale, 0, font);
	float        h     = CG_Text_Height_Ext("A", scale, 0, font);
	float        x     = comp->location.x;

	switch (comp->alignText)
	{
	case ITEM_ALIGN_RIGHT:
		x += comp->location.w - w;
		break;
	case ITEM_ALIGN_CENTER:
	case ITEM_ALIGN_CENTER2:
		x += (comp->location.w - w) * .5f;
		break;
	default:
		break;
	}

	*y += h;
	CG_Text_Paint_Ext(x, *y, scale, scale, comp->colorMain, str, 0, 0, comp->styleText, font);
	*y += h * .6f;
}

/**
 * @brief HUD component: the selected strafe run and its timer, grey while
 * waiting for the start zone, counting during the run. When finished, the
 * time is green if faster than the best run, red if slower, white if equal
 * or the first, followed by the diff (red +, green -, white equal).
 *
 * Below, in a smaller font, "cpN: time diff" for the last checkpoint
 * reached, or with style 2 for every checkpoint of the current run. Only
 * the diffs are colored. Style 1 hides the run name. Style 4 adds the
 * strafe accuracy of each segment: start or previous checkpoint to the
 * checkpoint, last checkpoint to the finish on the timer line.
 * @param[in] comp
 */
void CG_DrawStrafeRunTimer(hudComponent_t *comp)
{
	float      scale = CG_ComputeScale(comp);
	float      y     = comp->location.y;
	const char *timer;
	int        i;

	switch (sr.state)
	{
	case SR_READY:
		timer = va(S_COLOR_MDGREY "%s", CG_StrafeRunFormatTime(0));
		break;
	case SR_RUNNING:
		// command time, like the server's timer, so it runs smoothly with prediction
		timer = CG_StrafeRunFormatTime(MAX(0, cg.predictedPlayerState.commandTime - sr.startTime));
		break;
	case SR_FINISHED:
		timer = va("%s%s%s%s%s", sr.finishColor ? sr.finishColor : S_COLOR_WHITE, CG_StrafeRunFormatTime(sr.time), sr.finishDiff[0] ? " " : "", sr.finishDiff,
		           (comp->style & 4) ? CG_StrafeRunFormatAccuracy(sr.finishAccuracy) : "");
		break;
	default:
		return;
	}

	if (comp->showBackGround)
	{
		CG_FillRect(comp->location.x, comp->location.y, comp->location.w, comp->location.h, comp->colorBackground);
	}

	if (comp->showBorder)
	{
		CG_DrawRect_FixedBorder(comp->location.x, comp->location.y, comp->location.w, comp->location.h, 1, comp->colorBorder);
	}

	if (!(comp->style & 1))
	{
		CG_StrafeRunDrawLine(comp, &y, va("%d. %s", sr.number, sr.name), scale);
	}

	CG_StrafeRunDrawLine(comp, &y, timer, scale);

	for (i = (comp->style & 2) ? 0 : MAX(0, sr.numSplits - 1); i < sr.numSplits; i++)
	{
		CG_StrafeRunDrawLine(comp, &y, (comp->style & 4) ? va("%s%s", sr.splits[i], CG_StrafeRunFormatAccuracy(sr.splitAccuracy[i])) : sr.splits[i],
		                     scale * SR_CHECKPOINT_SCALE);
	}
}

/**
 * @brief Adds one triangle of a diamond
 */
static void CG_StrafeRunAddTriangle(const vec3_t a, const vec3_t b, const vec3_t c, const vec4_t color, float shade)
{
	polyVert_t verts[3];
	int        i;

	VectorCopy(a, verts[0].xyz);
	VectorCopy(b, verts[1].xyz);
	VectorCopy(c, verts[2].xyz);

	for (i = 0; i < 3; i++)
	{
		verts[i].st[0]       = 0;
		verts[i].st[1]       = 0;
		verts[i].modulate[0] = (byte)(color[0] * shade * 255);
		verts[i].modulate[1] = (byte)(color[1] * shade * 255);
		verts[i].modulate[2] = (byte)(color[2] * shade * 255);
		verts[i].modulate[3] = (byte)(color[3] * 255);
	}

	trap_R_AddPolyToScene(srMarkerShader, 3, verts);
}

/**
 * @brief A slowly spinning, bobbing diamond (octahedron), faces shaded so
 * it reads as 3D
 */
static void CG_StrafeRunDrawDiamond(const vec3_t origin, const vec4_t color)
{
	vec3_t center, top, bottom, ring[4];
	float  yaw = DEG2RAD(cg.time * 0.09f);
	float  c = cos(yaw) * SR_MARKER_HALF_W, s = sin(yaw) * SR_MARKER_HALF_W;
	int    i;

	if (!trap_R_inPVS(cg.refdef_current->vieworg, origin))
	{
		return;
	}

	VectorCopy(origin, center);
	center[2] += sin(cg.time * 0.004f) * 3.f;

	VectorCopy(center, top);
	top[2] += SR_MARKER_HALF_H;
	VectorCopy(center, bottom);
	bottom[2] -= SR_MARKER_HALF_H;

	// the four corners, a quarter turn apart
	VectorSet(ring[0], center[0] + c, center[1] + s, center[2]);
	VectorSet(ring[1], center[0] - s, center[1] + c, center[2]);
	VectorSet(ring[2], center[0] - c, center[1] - s, center[2]);
	VectorSet(ring[3], center[0] + s, center[1] - c, center[2]);

	for (i = 0; i < 4; i++)
	{
		float shade = (i & 1) ? 0.75f : 1.f;

		CG_StrafeRunAddTriangle(top, ring[i], ring[(i + 1) % 4], color, shade);
		CG_StrafeRunAddTriangle(bottom, ring[i], ring[(i + 1) % 4], color, shade * 0.6f);
	}
}

/**
 * @brief The 12 edges of a zone
 */
static void CG_StrafeRunDrawBox(const srZone_t *zone, const vec4_t color)
{
	vec3_t corners[8];
	int    i;

	for (i = 0; i < 8; i++)
	{
		corners[i][0] = (i & 1) ? zone->maxs[0] : zone->mins[0];
		corners[i][1] = (i & 2) ? zone->maxs[1] : zone->mins[1];
		corners[i][2] = (i & 4) ? zone->maxs[2] : zone->mins[2];
	}

	for (i = 0; i < 8; i++)
	{
		// connect each corner with the ones differing in one axis, once
		if (!(i & 1))
		{
			CG_DrawLine(corners[i], corners[i | 1], 2.f, color, srMarkerShader);
		}
		if (!(i & 2))
		{
			CG_DrawLine(corners[i], corners[i | 2], 2.f, color, srMarkerShader);
		}
		if (!(i & 4))
		{
			CG_DrawLine(corners[i], corners[i | 4], 2.f, color, srMarkerShader);
		}
	}
}

/**
 * @brief Adds the selected run's markers to the scene: a white diamond for
 * its start zones (above the first), a blue one per checkpoint and a green
 * one for its finish zones (above the first). During a run, the start and
 * the checkpoints already reached are hidden. With cg_strafeRunDebug
 * (straferun_debug) the
 * run's zone boxes are drawn too, in the same colors.
 */
void CG_StrafeRun_AddToScene(void)
{
	qboolean running = sr.state == SR_RUNNING;
	int      i;

	if (sr.state == SR_NONE)
	{
		return;
	}

	if (sr.numStarts && !running)
	{
		CG_StrafeRunDrawDiamond(sr.starts[0].marker, srStartColor);
	}

	for (i = running ? sr.numSplits : 0; i < sr.numCheckpoints; i++)
	{
		CG_StrafeRunDrawDiamond(sr.checkpoints[i].marker, srCheckpointColor);
	}

	if (sr.numFinishes)
	{
		CG_StrafeRunDrawDiamond(sr.finishes[0].marker, srFinishColor);
	}

	if (cg_strafeRunDebug.integer)
	{
		for (i = 0; i < sr.numStarts; i++)
		{
			CG_StrafeRunDrawBox(&sr.starts[i], srStartColor);
		}
		for (i = 0; i < sr.numCheckpoints; i++)
		{
			CG_StrafeRunDrawBox(&sr.checkpoints[i], srCheckpointColor);
		}
		for (i = 0; i < sr.numFinishes; i++)
		{
			CG_StrafeRunDrawBox(&sr.finishes[i], srFinishColor);
		}
	}
}
