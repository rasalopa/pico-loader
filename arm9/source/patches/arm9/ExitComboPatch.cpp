#include "common.h"
#include "patches/PatchContext.h"
#include "patches/platform/LoaderPlatform.h"
#include "sharedMemory.h"
#include "ndsHeader.h"
#include "LoaderInfo.h"
#include "OSResetSystemPatchCode.h"
#include "ExitComboPatchCode.h"
#include "ExitComboPatch.h"

// ExitComboPatchCode.s reaches resetParam and the sdk card lock word from the exit
// request block. Both live in the same shared page in either mirror, so the distances
// are fixed.
static_assert(offsetof(shared_memory_twl_t, ntrSharedMem) + offsetof(shared_memory_ntr_t, resetParam)
    - offsetof(shared_memory_twl_t, exitRequest) == 0x5A0);
static_assert(offsetof(shared_memory_twl_t, ntrSharedMem) + offsetof(shared_memory_ntr_t, slot1Lock)
    - offsetof(shared_memory_twl_t, exitRequest) == 0x960);

// Tail of the SDK IRQ dispatcher: ldr r1, [pc, #8]; ldr r0, [r1, r0, lsl #2];
// ldr lr, [pc, #4]; bx r0. The irq table address and the irq return address
// literals follow directly after these four instructions. This four-word
// table-dispatch-and-branch sequence is highly distinctive, so it is searched
// for directly rather than anchoring on the dispatcher prologue, whose exact
// bytes vary across SDK versions.
static const u32 sIrqDispatchTailPattern[] = { 0xE59F1008u, 0xE7910100u, 0xE59FE004u, 0xE12FFF10u };

// Dispatchers only one game has. The hook replaces two words, and what follows counts
// from the first of them.
struct own_dispatcher_t
{
    u32 pattern[4];
    u32 hookWord; // in the pattern
    u32 displaced[2]; // after a load of the irq table address in r1
    u32 callWord;
    u32 call[2]; // the load of lr and the bx, checked as well
    u32 tableLiteral;
    u32 returnLiteral;
    u32 resumeToReturn; // in bytes, from the word after the hook to the irq return address
};

static const own_dispatcher_t sOwnDispatchers[] =
{
    // Black Sigil: ldr r1, [pc, #0x44]; ldr r0, [r1, r0, lsl #2]; mrs r3, cpsr; bic r3, r3, #0xDF
    { { 0xE59F1044u, 0xE7910100u, 0xE10F3000u, 0xE3C330DFu }, 0, { 0xE7910100u, 0xE1A00000u },
        7, { 0xE59FE02Cu, 0xE12FFF10u }, 19, 20, 0x1C },
    // Viva Pinata: ldr r1, [pc, #0x14]; rsbs r0, r0, #31; ldr r2, [r1, r0, lsl #2]; cmp r0, #10
    { { 0xE59F1014u, 0xE270001Fu, 0xE7912100u, 0xE350000Au }, 2, { 0xE7912100u, 0xE350000Au },
        3, { 0x159FE004u, 0xE12FFF12u }, 5, 6, 0x14 }
};

// Whether a word can be an arm instruction with condition al, eq or ne.
static bool IsLikelyArm(u32 word)
{
    u32 condition = word >> 28;
    return condition == 0xE || condition <= 1;
}

// Retail games fill the gaps between the secure area system calls with random bytes, but
// some romhacks keep code of their own there. These are words such code jumps or returns
// with. The filler of a few games holds one of the last two, so those need code ahead.
static bool HoldsArmBranch(const void* start, u32 size, const void* gapsStart)
{
    const u32* words = (const u32*)start;
    for (u32 i = 0; i < size / 4; i++)
    {
        const u32* word = &words[i];
        if (*word == 0xE51FF004 ||              // ldr pc, [pc, #-4]
            (*word & 0xFFFFFFF0) == 0xE12FFF10) // bx rN
        {
            return true;
        }
        if (((*word & 0xFFFFF000) == 0xE59FF000 ||  // ldr pc, [pc, #imm]
             (*word & 0xFFFF8000) == 0xE8BD8000) && // pop {..., pc}
            word >= (const u32*)gapsStart + 3 &&
            IsLikelyArm(word[-1]) + IsLikelyArm(word[-2]) + IsLikelyArm(word[-3]) >= 2)
        {
            return true;
        }
    }
    return false;
}

bool ExitComboPatch::FindPatchTarget(PatchContext& patchContext)
{
    _dispatchTail = patchContext.FindPattern32(sIrqDispatchTailPattern, sizeof(sIrqDispatchTailPattern));
    if (_dispatchTail)
    {
        LOG_DEBUG("Irq dispatch tail found at 0x%p\n", _dispatchTail);
    }
    else
    {
        for (const auto& dispatcher : sOwnDispatchers)
        {
            u32* found = patchContext.FindPattern32(dispatcher.pattern, sizeof(dispatcher.pattern));
            if (!found)
                continue;
            u32* hook = found + dispatcher.hookWord;
            if (hook[dispatcher.callWord] == dispatcher.call[0] && hook[dispatcher.callWord + 1] == dispatcher.call[1])
            {
                _dispatchTail = hook;
                _ownDispatcher = &dispatcher;
                LOG_DEBUG("Own irq dispatcher found at 0x%p\n", _dispatchTail);
                return true;
            }
        }
        LOG_DEBUG("Irq dispatch tail not found\n");
    }
    return true; // optional patch
}

void ExitComboPatch::ApplyPatch(PatchContext& patchContext)
{
    if (!_dispatchTail)
        return;

    // A game without an OS_ResetSystem of its own gets the reboot code from here.
    // That code calls the platform sd read code, which the card read patches have
    // already put in on a platform that reads the rom from the sd card. Otherwise
    // it would take patch heap that is not counted below.
    auto& patchCodes = patchContext.GetPatchCodeCollection();
    bool emitRebootCode = !_osResetSystemPatch->HasTarget();
    if (emitRebootCode && !patchContext.GetLoaderPlatform()->HasSdReadPatchCode(patchCodes))
        return;

    // Everything this patch takes from the patch heap, in the order it is taken
    // below. It only gets what the mandatory patches left, and all of it or
    // nothing: Alloc halts when nothing fits, so the whole sequence is tried first.
    const u32 sizes[] =
    {
        // OSResetSystemPatch::EmitRebootCode
        sizeof(loader_info_t),
        SECTION_SIZE(patch_osresetsystem_boot),
        SECTION_SIZE(patch_osresetsystem),
        // each piece before the one that jumps to it
        SECTION_SIZE(patch_exitcombo_teardown),
        SECTION_SIZE(patch_exitcombo_wait),
        SECTION_SIZE(patch_exitcombo_check),
        _ownDispatcher ? SECTION_SIZE(patch_exitcombo_ownhook) : SECTION_SIZE(patch_exitcombo_hook)
    };
    constexpr u32 sizeCount = sizeof(sizes) / sizeof(sizes[0]);
    u32 first = emitRebootCode ? 0 : 3;
    void* addresses[sizeCount];
    auto& patchHeap = patchContext.GetPatchHeap();
    if (!patchHeap.CanAllocInOrder(&sizes[first], sizeCount - first, &addresses[first]))
    {
        LOG_DEBUG("No room for the exit combo\n");
        return;
    }

    // The mandatory patches took what they needed already; this takes more of the
    // same gaps, so leave the exit out rather than write over a romhack's code.
    auto romHeader = (const nds_header_ntr_t*)TWL_SHARED_MEMORY->ntrSharedMem.romHeader;
    for (u32 i = first; i < sizeCount; i++)
    {
        if (HoldsArmBranch(addresses[i], sizes[i], (const void*)romHeader->arm9LoadAddress))
        {
            LOG_DEBUG("Exit combo space holds code, left out\n");
            return;
        }
    }

    // Keep what the game has where all of it goes, to put it back should the arm7
    // half not make it. Before anything goes in: loader_info_t is copied over as
    // soon as it is allocated. Every size is a whole number of words.
    u32 savedWords = 0;
    for (u32 i = first; i < sizeCount; i++)
        savedWords += sizes[i] / 4;
    _savedGameWords = new u32[savedWords];
    _savedRegionCount = 0;
    savedWords = 0;
    for (u32 i = first; i < sizeCount; i++)
    {
        _savedRegionAddress[_savedRegionCount] = (u32)addresses[i];
        _savedRegionSize[_savedRegionCount++] = sizes[i];
        for (u32 j = 0; j < sizes[i] / 4; j++)
            _savedGameWords[savedWords++] = ((const u32*)addresses[i])[j];
    }

    if (emitRebootCode)
    {
        _osResetSystemPatch->EmitRebootCode(patchContext);
    }
    auto rebootCode = _osResetSystemPatch->GetRebootCode();

    u32 blockAddress = (u32)&TWL_SHARED_MEMORY->exitRequest;
    if (!patchContext.GetSdkVersion().IsTwlSdk())
    {
        // SDK2-4 games access shared memory through the NTR mirror
        blockAddress -= 0x800000;
    }

    auto teardown = patchCodes.AddUniquePatchCode<ExitComboTeardownPatchCode>(patchHeap,
        rebootCode->GetPoolAtTarget(), rebootCode->GetBootLoaderBinariesFunction());
    auto wait = patchCodes.AddUniquePatchCode<ExitComboWaitPatchCode>(patchHeap, teardown);
    auto check = patchCodes.AddUniquePatchCode<ExitComboCheckPatchCode>(patchHeap, wait);
    const void* hookEntry;
    if (_ownDispatcher)
    {
        auto dispatcher = (const own_dispatcher_t*)_ownDispatcher;
        hookEntry = patchCodes.AddUniquePatchCode<ExitComboOwnHookPatchCode>(patchHeap, blockAddress, check,
            _dispatchTail[dispatcher->tableLiteral], dispatcher->displaced[0], dispatcher->displaced[1],
            _dispatchTail[dispatcher->returnLiteral] - dispatcher->resumeToReturn)->GetEntryFunction();
    }
    else
    {
        hookEntry = patchCodes.AddUniquePatchCode<ExitComboHookPatchCode>(patchHeap, blockAddress, check,
            _dispatchTail[4],  // irq table address literal
            _dispatchTail[5])->GetEntryFunction(); // irq return address literal
    }

    LOG_DEBUG("Exit combo hook 0x%p, check 0x%p, wait 0x%p, teardown 0x%p\n", hookEntry,
        check->GetEntryFunction(), wait->GetEntryFunction(), teardown->GetEntryFunction());
    // Each entry is the start of its piece, so this only fails if Alloc ever stops
    // doing what CanAllocInOrder does. The pieces are copied in anyway, but without
    // the hook nothing reaches them, and what was saved is not what they cover.
    if (teardown->GetEntryFunction() != addresses[3] || wait->GetEntryFunction() != addresses[4] ||
        check->GetEntryFunction() != addresses[5] || hookEntry != addresses[6])
    {
        LOG_WARNING("Exit combo pieces not where planned, left out\n");
        delete[] _savedGameWords;
        _savedGameWords = nullptr;
        return;
    }

    _savedTail[0] = _dispatchTail[0];
    _savedTail[1] = _dispatchTail[1];
    _hookEntry = (u32)hookEntry;
    _dispatchTail[0] = 0xE51FF004; // ldr pc,= address
    _dispatchTail[1] = _hookEntry;
    _installed = 1;

    LOG_DEBUG("Exit combo enabled\n");
}

void ExitComboPatch::Deactivate()
{
    if (!_installed)
        return;

    // the hook only if it still jumps into the pieces
    if (_dispatchTail[0] == 0xE51FF004 && _dispatchTail[1] == _hookEntry)
    {
        _dispatchTail[0] = _savedTail[0];
        _dispatchTail[1] = _savedTail[1];
    }

    // and what the game had where the pieces and the reboot code went
    u32 savedWords = 0;
    for (u32 i = 0; i < _savedRegionCount; i++)
    {
        u32* region = (u32*)_savedRegionAddress[i];
        for (u32 j = 0; j < _savedRegionSize[i] / 4; j++)
            region[j] = _savedGameWords[savedWords++];
    }

    delete[] _savedGameWords;
    _savedGameWords = nullptr;
    _installed = 0;

    LOG_DEBUG("Exit combo taken back out\n");
}
