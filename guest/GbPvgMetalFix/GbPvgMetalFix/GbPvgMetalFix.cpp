//
//  GbPvgMetalFix.cpp
//
//  Lilu plugin for the gb-pvg virtual GPU guest (macOS Tahoe 26.x, x86_64).
//
//  AppleParavirtDevice does not implement -[MTLDevice targetDeviceArchitecture], so the base _MTLDevice returns nil.
//  RenderBox loads a Metal binary archive for every custom effect and +[MTLLoader sliceIDForDevice:...] asserts on the
//  nil: iconservicesagent and Spotlight crash-loop, and every app that needs an icon at launch waits for IconServices
//  and never shows a window. The patch below turns the `je <assert>` after the nil check into two NOPs: messaging nil
//  returns 0, the slice id becomes 0, no slice matches, the archive load fails with an ordinary NSError.
//
//  Mechanism: the same one RestrictEvents uses for AppleSystemInfo. Every page of the dyld shared cache passes through
//  cs_validate_page when it is first mapped; the page is patched in memory there, before any process executes it.
//

#include <Headers/plugin_start.hpp>
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_user.hpp>

#include "vnode_types.hpp"

extern "C" {
#include <sys/vnode.h>
#include <sys/param.h>
#include <kern/clock.h>
}

static const char *bootargOff[] {
	"-gbmfoff"
};

static const char *bootargDebug[] {
	"-gbmfdbg"
};

static const char *bootargBeta[] {
	"-gbmfbeta"
};

static mach_vm_address_t orgCsValidateFunc;

// Bytes of +[MTLLoader sliceIDForDevice:legacyDriverVersion:airntDriverVersion:] around the nil check
// (testq %rax,%rax; je assert; ...), taken from macOS 26.5.2 (25F84). The patch changes `74 73` (je) into `90 90`.
#include "GbPvgMetalFixPattern.hpp"

// Optional (boot-arg gbmfprofile=<value>): -[AppleParavirtDevice featureProfile] in AppleParavirtGPUMetal is
// `push rbp; mov rbp,rsp; mov eax,0x2710; pop rbp; ret` (MTLFeatureSet_macOS_GPUFamily1_v1), and every family the guest
// reports derives from it. Measured on macOS 26.5.2 (ADR-014): 10001 reports Mac2+Common3, 10002 also Metal3, any other
// value above 10002 asserts in -[_MTLDevice initLimits]. The patch rewrites the immediate in memory only.
static uint32_t gbmfProfile = 0;
static const uint8_t gbmfProfFind[] = { 0x55, 0x48, 0x89, 0xe5, 0xb8, 0x10, 0x27, 0x00, 0x00, 0x5d, 0xc3 };
static const char gbmfProfPath[] = "AppleParavirtGPUMetal.bundle/Contents/MacOS/AppleParavirtGPUMetal";

// Optional (boot-arg gbmfargbuf=1): -[_MTLDevice indirectArgumentBufferCapabilities] in the Metal framework (dyld shared cache) is
// `xor eax,eax; ret` and nothing in the paravirtual plugin overrides it, so -[_MTLDevice argumentBuffersSupport]
// (= (~caps & 7) == 0 ? Tier2 : Tier1) says Tier1. The patch makes it return 7 (Tier2): `mov eax,7; ret; nop; nop`.
// Bytes from macOS 26.5.2 (25F84), 40 of them so the pattern is unique in the cache (ADR-014).
static bool gbmfArgBuf = false;
static const uint8_t gbmfAbFind[] = { 0x55, 0x48, 0x89, 0xe5, 0x31, 0xc0, 0x5d, 0xc3, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
	0x41, 0x55, 0x41, 0x54, 0x53, 0x50, 0x49, 0x89, 0xce, 0x49, 0x89, 0xd7, 0x48, 0x89, 0xfb, 0x4c, 0x8b, 0x25, 0xb2, 0x24, 0xca, 0x31, 0x48, 0x89 };
static const uint8_t gbmfAbRepl[] = { 0xb8, 0x07, 0x00, 0x00, 0x00, 0xc3, 0x90, 0x90, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
	0x41, 0x55, 0x41, 0x54, 0x53, 0x50, 0x49, 0x89, 0xce, 0x49, 0x89, 0xd7, 0x48, 0x89, 0xfb, 0x4c, 0x8b, 0x25, 0xb2, 0x24, 0xca, 0x31, 0x48, 0x89 };

// Optional (boot-arg gbmfnilenc=1): -[MTLIOAccelDevice newIndirectArgumentEncoderWithLayout:] is `push rbp; mov rbp,rsp; call abort`
// (the paravirtual plugin does not override it), so MoltenVK, Metal-2 argument-buffer apps and everything calling
// -newArgumentEncoderWithArguments: abort at start-up. The patch turns the first three bytes into `xor eax,eax; ret` (returns nil,
// which the API allows). 40 bytes of macOS 26.5.2 (25F84) incl. the next function so the pattern is unique (ADR-014).
static bool gbmfNilEnc = false;
static const uint8_t gbmfNeFind[] = { 0x55, 0x48, 0x89, 0xe5, 0xe8, 0x6d, 0x90, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0x55, 0x48, 0x89, 0xe5, 0x48, 0x8d, 0x3d, 0xc1, 0x48, 0x04, 0x00, 0x48, 0x8d, 0x15, 0xe4, 0x48, 0x04, 0x00, 0xbe };
static const uint8_t gbmfNeRepl[] = { 0x31, 0xc0, 0xc3, 0xe5, 0xe8, 0x6d, 0x90, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	0x55, 0x48, 0x89, 0xe5, 0x48, 0x8d, 0x3d, 0xc1, 0x48, 0x04, 0x00, 0x48, 0x8d, 0x15, 0xe4, 0x48, 0x04, 0x00, 0xbe };

// Optional (boot-arg gbmfswizzle=1): -[PGSerializer supportsSwizzledTextures] in AppleParavirtGPUMetal is `movsbl 0x32(%rdi),%eax`, a flag
// the guest never sets at the protocol rung it negotiates, so texture views created with a swizzle silently lose it (suite test 05b;
// Godot/MoltenVK text turns red because its R8 font atlas relies on a swizzled view). Forcing the getter to 1 makes the serializer emit
// the swizzle view record (0x1b) the host already decodes. Pattern = getter + setter (19 bytes, unique in the binary, macOS 26.5.2).
static bool gbmfSwizzle = false;
static const uint8_t gbmfSwFind[] = { 0x55, 0x48, 0x89, 0xe5, 0x0f, 0xbe, 0x47, 0x32, 0x5d, 0xc3, 0x55, 0x48, 0x89, 0xe5, 0x88, 0x57, 0x32, 0x5d, 0xc3 };
static const uint8_t gbmfSwRepl[] = { 0x55, 0x48, 0x89, 0xe5, 0x31, 0xc0, 0xff, 0xc0, 0x5d, 0xc3, 0x55, 0x48, 0x89, 0xe5, 0x88, 0x57, 0x32, 0x5d, 0xc3 };

// Optional (boot-arg gbmfswizzleview=1): make texture views carry their swizzle (suite test 05b, Godot/MoltenVK R8 atlas).
// -[AppleParavirtTexture initWithTexture:pixelFormat:textureType:levels:slices:swizzle:] (AppleParavirtGPUMetal x86_64 slice, vaddr 0x7878)
// always sends the RANGED serializer selector (selref cell 0x4d308 = ...levels:slices:baseTexture:allocator:, record 0x8) and drops the
// swizzle. The patch rewrites its call site (vaddr 0x791d..0x7961, 69 bytes, one page, no code cave) to call the swizzle variant
// -[PGSerializer newTextureViewWithPixelFormat:textureType:levels:slices:swizzle:baseTexture:allocator:] (0x490b, record 0x1b) whose
// selref cell is 0x4db18 (string 0x2b638). It is unconditional: identity views also become record 0x1b (the host decodes 0x1b, len>=56).
//
// Init arguments (SysV x86_64): rdi self, rsi _cmd, rdx texture(r14), rcx pixelFormat, r8 textureType, r9d swizzle (4-byte struct; the
// prologue saves it to [rbp-0x3c]); levels NSRange at [rbp+0x10] (loaded into r13/rbx -> r8/r9 of the callee), slices NSRange at
// [rbp+0x20]. Frame: 5 pushes + sub rsp,0x68 => rsp = rbp-0x90, 16-byte aligned (unchanged). Callee stack args at the call:
// [rsp]=slices (16 B), [rsp+0x10]=swizzle dword, [rsp+0x18]=baseTexture, [rsp+0x20]=allocator. rsp+0x20 = rbp-0x70 is free at the call
// (it is only reused after, by the `lea rdi,[rbp-0x70]` at 0x7af8); live locals are at rbp-0x30..rbp-0x60.
// Rewritten instructions (original sequence in the Find array):
//   mov rdi,rax                  serializer (the old `mov r10,rbx` is dropped: msgSend goes straight into r15)
//   mov rsi,[rip+0x4db18]        swizzle selector (was cell 0x4d308)
//   mov [rbp-0x60],r15           keep the allocator for the later `mov rbx,[rbp-0x60]` (unchanged from the original)
//   mov [rsp+0x20],r15           allocator moves up one slot (new last outgoing argument)
//   mov r15,rbx                  r15 = objc_msgSend, used by the original code after the call (call r15 at 0x7977)
//   mov r13,[rbp+0x10]; mov rbx,[rbp+0x18]   levels, as before (r13/rbx are read after the call)
//   movups xmm0,[rbp+0x20]; movups [rsp],xmm0   slices copy, as before
//   mov eax,[rbp-0x3c]; mov [rsp+0x10],eax     NEW: the swizzle dword (callee reads only 32 bits at its rbp+0x20)
//   mov [rsp+0x18],r14           baseTexture moves up one slot
//   mov rdx,[rbp-0x48]; mov rcx,[rbp-0x38]; mov r8,r13; mov r9,rbx   pixelFormat, type, levels, as before
//   call r15; nop; nop           (69 bytes in, 67 of code + 2 nops)
// Bytes from macOS 26.5.2 (25F84); the whole 69-byte window is the Find pattern (unique in the slice).
static bool gbmfSwView = false;
static const uint8_t gbmfSvFind[] = {
	0x49, 0x89, 0xda, 0x48, 0x8b, 0x35, 0xe1, 0x59, 0x04, 0x00, 0x48, 0x8d, 0x4d, 0x10, 0x4c, 0x8b,
	0x29, 0x48, 0x8b, 0x59, 0x08, 0x48, 0x8d, 0x4d, 0x20, 0x0f, 0x10, 0x01, 0x0f, 0x11, 0x04, 0x24,
	0x4c, 0x89, 0x7d, 0xa0, 0x4c, 0x89, 0x7c, 0x24, 0x18, 0x4c, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89,
	0xc7, 0x48, 0x8b, 0x55, 0xb8, 0x48, 0x8b, 0x4d, 0xc8, 0x4d, 0x89, 0xe8, 0x49, 0x89, 0xd9, 0x4d,
	0x89, 0xd7, 0x41, 0xff, 0xd2 };
static const uint8_t gbmfSvRepl[] = {
	0x48, 0x89, 0xc7, 0x48, 0x8b, 0x35, 0xf1, 0x61, 0x04, 0x00, 0x4c, 0x89, 0x7d, 0xa0, 0x4c, 0x89,
	0x7c, 0x24, 0x20, 0x49, 0x89, 0xdf, 0x4c, 0x8b, 0x6d, 0x10, 0x48, 0x8b, 0x5d, 0x18, 0x0f, 0x10,
	0x45, 0x20, 0x0f, 0x11, 0x04, 0x24, 0x8b, 0x45, 0xc4, 0x89, 0x44, 0x24, 0x10, 0x4c, 0x89, 0x74,
	0x24, 0x18, 0x48, 0x8b, 0x55, 0xb8, 0x48, 0x8b, 0x4d, 0xc8, 0x4d, 0x89, 0xe8, 0x49, 0x89, 0xd9,
	0x41, 0xff, 0xd7, 0x90, 0x90 };

// Self-test (always on): one record per patch. A page that matches is logged once as `applied`; 120 s after boot every patch that was
// requested but never matched is logged as `pattern NOT found`, so a new macOS build fails loudly in `log show` / dmesg instead of silently.
struct GbmfPatch {
	const char *name;
	const char *target;   // path fragment of the file that holds it ("dyld shared cache" for the cache)
	bool enabled;
	bool applied;
	uint32_t pages;       // pages of the target file validated so far
};
enum { PNil, PProfile, PNilEnc, PArgBuf, PSwFlag, PSwView, PCount };
static GbmfPatch gbmfPatches[PCount] = {
	{ "nil-arch-assert", "dyld shared cache", true,  false, 0 },
	{ "profile",         gbmfProfPath,        false, false, 0 },
	{ "nil-encoder",     "dyld shared cache", false, false, 0 },
	{ "argbuf",          "dyld shared cache", false, false, 0 },
	{ "swizzle-flag",    gbmfProfPath,        false, false, 0 },
	{ "swizzle-view",    gbmfProfPath,        false, false, 0 },
};
static clock_sec_t gbmfStart = 0;
static bool gbmfSelfTestDone = false;

static inline void gbmfMark(int id, bool hit) {
	if (hit && !gbmfPatches[id].applied) {
		gbmfPatches[id].applied = true;
		SYSLOG("gbmf", "%s applied", gbmfPatches[id].name);
	}
}

static void gbmfSelfTest() {
	if (gbmfSelfTestDone)
		return;
	clock_sec_t sec; clock_usec_t usec;
	clock_get_system_microtime(&sec, &usec);
	if (!gbmfStart) { gbmfStart = sec; return; }
	if (sec - gbmfStart < 120)
		return;
	gbmfSelfTestDone = true;
	for (int i = 0; i < PCount; i++) {
		if (gbmfPatches[i].enabled && !gbmfPatches[i].applied)
			SYSLOG("gbmf", "%s pattern NOT found in %s (%u pages of it validated; page not mapped yet, or this macOS build differs)",
			       gbmfPatches[i].name, gbmfPatches[i].target, gbmfPatches[i].pages);
	}
}

static void patchPage(vnode_t vp, const void *data, vm_size_t size) {
	char path[PATH_MAX];
	int pathlen = PATH_MAX;
	if (vn_getpath(vp, path, &pathlen) != 0)
		return;
	if (UserPatcher::matchSharedCachePath(path)) {
		gbmfPatches[PNil].pages++; gbmfPatches[PNilEnc].pages++; gbmfPatches[PArgBuf].pages++;
		if (UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfFind, sizeof(gbmfFind), gbmfRepl, sizeof(gbmfRepl)))) {
			gbmfMark(PNil, true);
		}
		if (gbmfNilEnc && UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfNeFind, sizeof(gbmfNeFind), gbmfNeRepl, sizeof(gbmfNeRepl)))) {
			gbmfMark(PNilEnc, true);
		}
		if (gbmfArgBuf && UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfAbFind, sizeof(gbmfAbFind), gbmfAbRepl, sizeof(gbmfAbRepl)))) {
			gbmfMark(PArgBuf, true);
		}
	} else if ((gbmfProfile || gbmfSwizzle || gbmfSwView) && strstr(path, gbmfProfPath)) {
		gbmfPatches[PProfile].pages++; gbmfPatches[PSwFlag].pages++; gbmfPatches[PSwView].pages++;
		if (gbmfProfile) {
			uint8_t repl[sizeof(gbmfProfFind)];
			memcpy(repl, gbmfProfFind, sizeof(repl));
			repl[5] = gbmfProfile & 0xff;
			repl[6] = (gbmfProfile >> 8) & 0xff;
			if (UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfProfFind, sizeof(gbmfProfFind), repl, sizeof(repl)))) {
				gbmfMark(PProfile, true);
			}
		}
		if (gbmfSwizzle && UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfSwFind, sizeof(gbmfSwFind), gbmfSwRepl, sizeof(gbmfSwRepl)))) {
			gbmfMark(PSwFlag, true);
		}
		if (gbmfSwView && UNLIKELY(KernelPatcher::findAndReplace(const_cast<void *>(data), size, gbmfSvFind, sizeof(gbmfSvFind), gbmfSvRepl, sizeof(gbmfSvRepl)))) {
			gbmfMark(PSwView, true);
		}
	}
	gbmfSelfTest();
}

static void csValidatePageBigSur(vnode_t vp, memory_object_t pager, memory_object_offset_t page_offset, const void *data, int *validated_p, int *tainted_p, int *nx_p) {
	FunctionCast(csValidatePageBigSur, orgCsValidateFunc)(vp, pager, page_offset, data, validated_p, tainted_p, nx_p);
	patchPage(vp, data, PAGE_SIZE);
}

PluginConfiguration ADDPR(config) {
	xStringify(PRODUCT_NAME),
	parseModuleVersion(xStringify(MODULE_VERSION)),
	LiluAPI::AllowNormal | LiluAPI::AllowInstallerRecovery | LiluAPI::AllowSafeMode,
	bootargOff,
	arrsize(bootargOff),
	bootargDebug,
	arrsize(bootargDebug),
	bootargBeta,
	arrsize(bootargBeta),
	KernelVersion::BigSur,
	KernelVersion::Tahoe,
	[]() {
		DBGLOG("gbmf", "plugin loaded");
		uint32_t sw = 0;
		if (PE_parse_boot_argn("gbmfswizzle", &sw, sizeof(sw)) && sw) {
			gbmfSwizzle = true;
			SYSLOG("gbmf", "swizzled textures override");
			gbmfPatches[PSwFlag].enabled = true;
		}
		uint32_t sv = 0;
		if (PE_parse_boot_argn("gbmfswizzleview", &sv, sizeof(sv)) && sv) {
			gbmfSwView = true;
			gbmfPatches[PSwView].enabled = true;
			SYSLOG("gbmf", "swizzle view call-site override");
		}
		uint32_t ne = 0;
		if (PE_parse_boot_argn("gbmfnilenc", &ne, sizeof(ne)) && ne) {
			gbmfNilEnc = true;
			gbmfPatches[PNilEnc].enabled = true;
			SYSLOG("gbmf", "indirect argument encoder nil override");
		}
		uint32_t ab = 0;
		if (PE_parse_boot_argn("gbmfargbuf", &ab, sizeof(ab)) && ab) {
			gbmfArgBuf = true;
			gbmfPatches[PArgBuf].enabled = true;
			SYSLOG("gbmf", "argument buffers tier 2 override");
		}
		uint32_t prof = 0;
		if (PE_parse_boot_argn("gbmfprofile", &prof, sizeof(prof)) && prof >= 10000 && prof <= 10002) {
			gbmfProfile = prof;
			gbmfPatches[PProfile].enabled = true;
			SYSLOG("gbmf", "featureProfile override %u", prof);
		}
		lilu.onPatcherLoadForce([](void *user, KernelPatcher &patcher) {
			KernelPatcher::RouteRequest csRoute("_cs_validate_page", csValidatePageBigSur, orgCsValidateFunc);
			if (!patcher.routeMultipleLong(KernelPatcher::KernelID, &csRoute, 1))
				SYSLOG("gbmf", "failed to route cs validation pages");
		});
	}
};
