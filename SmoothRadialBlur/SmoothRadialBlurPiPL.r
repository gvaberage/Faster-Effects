#include "AEConfig.h"
#include "AE_EffectVers.h"

#ifndef AE_OS_WIN
	#include "AE_General.r"
#endif

/* keep in step with NAME / MATCH_NAME / flags / version in SmoothRadialBlur.cpp */
#ifdef SRB_FADE_COMPAT
	#define SRB_NAME "Smooth Radial Blur Fade"
	#define SRB_MATCH "GV Smooth Radial Blur Fade"
	#define SRB_OUTFLAGS 0x2200200
#else
	#define SRB_NAME "Smooth Radial Blur"
	#define SRB_MATCH "GV Smooth Radial Blur"
	#define SRB_OUTFLAGS 0x2000200
#endif

resource 'PiPL' (16000) {
	{
		Kind { AEEffect },
		Name { SRB_NAME },
		Category { "Blur & Sharpen" },
#ifdef AE_OS_WIN
		CodeWin64X86 {"EffectMain"},
#elif defined(AE_OS_MAC)
		CodeMacIntel64 {"EffectMain"},
		CodeMacARM64 {"EffectMain"},
#endif
		AE_PiPL_Version { 2, 0 },
		AE_Effect_Spec_Version { PF_PLUG_IN_VERSION, PF_PLUG_IN_SUBVERS },
		AE_Effect_Version { 557057 /* 1.1 */ },
		AE_Effect_Info_Flags { 0 },
		AE_Effect_Global_OutFlags { SRB_OUTFLAGS },
#ifdef AE_OS_WIN
		AE_Effect_Global_OutFlags_2 { 0x8001400 }, /* no GPU yet */
#else
		AE_Effect_Global_OutFlags_2 { 0xA001400 },
#endif
		AE_Effect_Match_Name { SRB_MATCH },
		AE_Reserved_Info { 8 },
		AE_Effect_Support_URL { "" }
	}
};
