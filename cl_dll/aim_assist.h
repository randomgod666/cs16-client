// Client-side aim assist for hlsdk-portable (cl_dll).
// Modes: smooth, snap, plus touch friction (look slowdown over a target).
#pragma once

struct usercmd_s;

// Registers the aim_* cvars. Call once from CHud::Init (hud.cpp).
void AimAssist_Init();

// Call at the very end of CL_CreateMove (input.cpp), after the usercmd has
// been filled in. Adjusts cmd->viewangles (and the engine view unless
// aim_silent is set). Also refreshes the friction value used by
// AimAssist_LookScale().
void AimAssist_PostCreateMove( float frametime, int active, struct usercmd_s *cmd );

// Receives the server recoil punch angle (vec3, degrees). Call every frame from
// V_CalcNormalRefdef (view.cpp) with pparams->punchangle.
void AimAssist_SetPunch( const float *punchangle );

// Multiplier for touch look deltas, 1.0 when no friction applies.
// Use in FWGSInput::IN_ClientLookEvent (input_xash3d.cpp).
float AimAssist_LookScale();
// Draws ESP boxes/names/distance. Call once per HUD redraw from CHud::Redraw (hud_redraw.cpp).
void AimAssist_DrawESP();
