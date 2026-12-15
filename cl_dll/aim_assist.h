// Client-side aim assist for cs16-client (cl_dll).
// Modes: smooth, snap, plus touch friction (look slowdown over a target),
// weapon filter, sticky target, hitbox aiming and a triggerbot.
#pragma once

struct usercmd_s;

// Registers the aim_* cvars. Call once from CHud::Init (hud.cpp).
void AimAssist_Init();

// Call at the very end of CL_CreateMove (input.cpp), after the usercmd has
// been filled in. Adjusts cmd->viewangles (and the engine view unless
// aim_silent is set), then runs the triggerbot on the final angles. Also
// refreshes the friction value used by AimAssist_LookScale().
void AimAssist_PostCreateMove( float frametime, int active, struct usercmd_s *cmd );

// Receives the server recoil punch angle (vec3, degrees). Call every frame from
// V_CalcNormalRefdef (view.cpp) with pparams->punchangle.
void AimAssist_SetPunch( const float *punchangle );

// Multiplier for touch look deltas, 1.0 when no friction applies.
// Use in FWGSInput::IN_ClientLookEvent (input_xash3d.cpp).
float AimAssist_LookScale();

// Draws ESP boxes/names/distance. Call once per HUD redraw from CHud::Redraw
// (hud_redraw.cpp).
void AimAssist_DrawESP();

// Tells the assist which weapon is in the player's hand, by classname (for example
// "weapon_knife"). Call it from the place where the HUD learns the current weapon
// (the CurWeapon message handler in ammo.cpp). Until it is called, aim_weaponfilter
// cannot decide and stays inactive.
void AimAssist_SetWeapon( const char *classname );

// Hands over the bones of one player model right after the studio renderer computed
// them. studioHeader is the model's studiohdr_t, boneTransform points at the first
// float of the renderer's bone transform array (MAXSTUDIOBONES matrices of 3 x 4).
// Call it from the studio renderer once per drawn player. Until it is called,
// aim_bone falls back to the hull-height points.
void AimAssist_CaptureHitboxes( int entIndex, const void *studioHeader, const float *boneTransform );
