// Names the build time corpus leaves out because recompiled code and the VM disagree on them today,
// each one a finding of the differential sweep. Remove an entry once the two agree. Lowercase
// tags that are not mnemonics select generator forms (see SkipUnit).

#ifdef PPC_DIFF_FUZZ_ALL_PROFILES
// Recompiled code throws "Unimplemented PPC instruction" for these; the VM runs them.
"crclr", "crmove", "crnot", "crset", "db8cyc", "db10cyc", "db12cyc", "ldbrx", "stdbrx", "lmw",
"lvlxl", "lvlxl128", "lvrxl", "lvrxl128", "lvsl128", "lvsr128", "rotld", "rotld.", "stvlxl",
"stvrxl", "stvrxl128", "stvxl128", "stvlxl128",
"bdz-cond",   // bc with BO 0, 2, 8, 10 (bdnzf, bdzf, bdnzt, bdzt): bdzt is unimplemented
"bc-bi",      // bdnz, bdz and bc 20 with a nonzero (ignored) BI field decode as plain "bc"
"bc-always",  // bc 20,BI (branch always written as bc) is unimplemented
// A UIMM with its reserved high bits set: recompiled code computes 3 - UIMM (7 -, 15 -) unmasked.
"vspltb", "vsplth", "vspltw", "vspltw128",
#endif

#ifdef PPC_DIFF_FUZZ_GAME_PROFILE
// fpcr_sticky_ftz leaves host flush to zero on for scalar code while VSCR[NJ] is 1, so single
// precision loads, stores and rounding flush denormals the guest keeps.
"lfs", "lfsu", "lfsx", "lfsux", "stfs", "stfsu", "stfsx", "stfsux", "frsp", "fadds", "fsubs",
"fmuls", "fdivs", "fmadds", "fmsubs", "fnmadds", "fnmsubs", "fsqrts", "fcfid",
// -std::fma() negates a propagated NaN when clang emits a separate fneg (title flags).
"fnmadd", "fnmsub",
// [vector_math] fast (the default): host arithmetic instead of the guest estimate and fusion.
"fres", "frsqrte", "vrefp", "vrefp128", "vrsqrtefp", "vrsqrtefp128", "vexptefp", "vexptefp128",
"vmaddfp", "vmaddfp128", "vmaddcfp128", "vnmsubfp", "vnmsubfp128", "vmsum3fp128", "vmsum4fp128",
#endif
