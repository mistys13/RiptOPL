/* Physical-disc RetroAchievements support, based on hacan359's RA disc mode.
 * Upstream: https://github.com/hacan359/Open-PS2-Loader/tree/cb713e686acb2fb63de20aa44b3fd4e8c59ca680
 * Academic Free License 3.0; see LICENSE.
 */
#include <stdio.h>
#include <string.h>

#include "include/host.h"
#include "include/raii.h"
#include "include/opl.h"
#include "include/system.h"
#include "include/supportbase.h"
#include "include/rahash.h"
#include "include/rawatch.h"
#include "include/ranet.h"
#include "include/gui.h"
#include "include/lang.h"
#include "include/ioman.h"
#include "include/iosupport.h"
#include "include/mmcesupport.h"
#include "include/discsupport.h"
#include "include/achievements.h"

// The disc-support state (the busy latch serialising the deferred check against launches) and the
// operations on it. Defined in this translation unit rather than a header because the source-
// scraping RA disc test compiles this file's body with its #includes removed; the class has to be
// part of that body. One instance; discIdentity/discSupportPrefix stay free helpers (they touch
// no state), and the discCheckBusy/discCheckSupportDeferred/discLaunch API remains as forwarders.
class DiscSupport
{
public:
    int checkBusy() { return busy_ || sbHashGameBusy() || achievementsBusy(); }
    int checkSupportDeferred();
    int cancelCheck()
    {
        if (!busy_)
            return 0;
        if (++generation_ == 0)
            ++generation_;
        // The I/O worker owns Ranet's peer state; it observes this generation
        // change and invalidates the peer on its own thread.
        return 1;
    }
    int checkCurrent(unsigned int generation) const { return generation_ == generation; }
    unsigned int queuedGeneration() const { return queuedGeneration_; }
    void launch(int (*progress)(void));
    void checkWorker();

    void invalidateCheck()
    {
        checked_ = 0;
        checkedGeneration_ = 0;
        checkedLegacy_ = 0;
        checkedBootPath_[0] = checkedStartup_[0] = checkedHash_[0] = '\0';
    }

    void rememberCheck(const char *bootPath, const char *startup, const char *hash,
                        unsigned int generation, int legacy)
    {
        snprintf(checkedBootPath_, sizeof(checkedBootPath_), "%s", bootPath);
        snprintf(checkedStartup_, sizeof(checkedStartup_), "%s", startup);
        snprintf(checkedHash_, sizeof(checkedHash_), "%s", hash);
        checkedGeneration_ = generation;
        checkedLegacy_ = legacy;
        checked_ = 1; // publish only after all identity fields and generation are complete
    }

    int matchesCheck(const char *bootPath, const char *startup) const
    {
        return checked_ && checkedGeneration_ == generation_ &&
               strcmp(checkedBootPath_, bootPath) == 0 &&
               strcmp(checkedStartup_, startup) == 0 && checkedHash_[0] != '\0';
    }

    const char *checkedHash() const { return checkedHash_; }
    int checkedLegacy() const { return checkedLegacy_; }

private:
    volatile int busy_ = 0;
    volatile int checked_ = 0;
    volatile unsigned int generation_ = 0;
    volatile unsigned int queuedGeneration_ = 0;
    volatile unsigned int checkedGeneration_ = 0;
    volatile int checkedLegacy_ = 0;
    char checkedBootPath_[64] = {};
    char checkedStartup_[16] = {};
    char checkedHash_[33] = {};
};

static DiscSupport gDiscSupport;

static int discCheckCancelled(void)
{
    return !gDiscSupport.checkCurrent(gDiscSupport.queuedGeneration());
}

// Compare the RAH1 tail with the exact image hash checked by the PC. RAH1 permits
// upper- or lower-case hex, while rcheevos emits lower-case MD5.
static int discHashEqual(const char *a, const char *b)
{
    int i;
    if (a == NULL || b == NULL || strlen(a) != 32 || strlen(b) != 32)
        return 0;
    for (i = 0; i < 32; i++) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'F')
            x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'F')
            y = (char)(y - 'A' + 'a');
        if (x != y)
            return 0;
    }
    return 1;
}

// The watch-list format keys games by their root boot executable (up to 15 chars).
// Keep the serial safe as a filename component and reject nested paths, malformed
// ISO version suffixes and names that cannot be represented by the RA watch-list key.
static int discIdentity(char *bootPath, char *startup, int (*progress)(void))
{
    const char *name, *end, *version;
    size_t len;
    int result;
    if (bootPath == NULL || startup == NULL)
        return -1;
    bootPath[0] = startup[0] = '\0';
    // Returned verbatim so SYS_DISC_CANCELLED survives: a user-ended wait must not surface as a
    // disc error here any more than it does on the plain Launch Disc path.
    result = sysGetDiscBootPath(bootPath, 64, progress);
    if (result < 0)
        return result;
    if (strncmp(bootPath, "cdrom0:", 7) != 0)
        return -1;
    name = bootPath + 7;
    if (*name == '\\' || *name == '/')
        name++;
    if (*name == '\\' || *name == '/' || *name == '\0')
        return -1;
    end = strchr(name, ';');
    len = end ? (size_t)(end - name) : strlen(name);
    if (len == 0 || len >= 16 || memchr(name, '\\', len) || memchr(name, '/', len))
        return -1;
    if (end != NULL) {
        version = end + 1;
        if (*version == '\0')
            return -1;
        while (*version != '\0') {
            if (*version < '0' || *version > '9')
                return -1;
            version++;
        }
    }
    if ((len == 1 && name[0] == '.') || (len == 2 && name[0] == '.' && name[1] == '.'))
        return -1;
    for (size_t i = 0; i < len; i++) {
        const char ch = name[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.'))
            return -1;
    }
    memcpy(startup, name, len);
    startup[len] = '\0';
    return 0;
}

static int discSupportPrefix(char *prefix, size_t size)
{
    const char *home = configGetHomePath();
    size_t len;
    if (home == NULL || home[0] == '\0')
        return -1;
    len = strlen(home);
    if (snprintf(prefix, size, "%s%s", home,
                 home[len - 1] == '/' || home[len - 1] == ':' ? "" : "/") >= (int)size)
        return -1;
    return 0;
}

// Queued on the IO worker via ioPutRequest; the free trampoline keeps the entry point stable for
// both the queue and the RA disc test, which calls it directly.
static void discCheckWorker(void);

int DiscSupport::checkSupportDeferred()
{
    if (checkBusy())
        return 0;
    invalidateCheck();
    ClearWatchList();
    raNetForgetPeer();
    if (++generation_ == 0)
        ++generation_;
    queuedGeneration_ = generation_;
    busy_ = 1;
    if (ioPutRequest(IO_CUSTOM_SIMPLEACTION, reinterpret_cast<void *>(&discCheckWorker)) != IO_OK) {
        busy_ = 0;
        return 0;
    }
    return 1;
}

void DiscSupport::checkWorker()
{
    char bootPath[64], startup[16], prefix[120], hash[33], info[96], info2[96];
    const unsigned int generation = queuedGeneration_;
    int result;
    invalidateCheck();
    auto releaseBusy = raii::scopeExit([this] { busy_ = 0; }); // every exit clears the busy latch
    if (!checkCurrent(generation)) {
        ClearWatchList();
        return;
    }
    if (discSupportPrefix(prefix, sizeof(prefix)) < 0) {
        host::ui().raNotice(_l(_STR_RA_DISC_HOME_ERROR), NULL);
        return;
    }
    // Prepare the physical-disc core and clear stale RA state before hashing or
    // asking the PC. This also fetches the IGR USB drivers while mc0: is available.
    host::launch().discCorePrepare(true);
    if (!checkCurrent(generation)) {
        ClearWatchList();
        return;
    }
    raHashLogOpen(prefix);
    raHashSetStepLog(&raHashStep);
    auto closeLog = raii::scopeExit([] { // runs before releaseBusy, as the old close_log/done labels did
        raHashSetStepLog(NULL);
        raHashLogClose();
    });
    int identity = discIdentity(bootPath, startup, NULL);
    if (!checkCurrent(generation)) {
        ClearWatchList();
        return;
    }
    if (identity < 0) {
        host::ui().raNotice(_l(_STR_DISC_LAUNCH_ERR), NULL);
        return;
    }
    // Hash on the I/O worker. The generation callback stops long reads when
    // the user cancels this check from the menu.
    int hashResult = raHashDisc(bootPath, startup, hash, &discCheckCancelled);
    if (hashResult == RA_HASH_CANCELLED || !checkCurrent(generation)) {
        ClearWatchList();
        return;
    }
    if (hashResult < 0) {
        host::ui().raNotice(_l(_STR_RA_DISC_HASH_FAILED), NULL);
        return;
    }
    raHashLogAdd("(disc)", startup, hash);

    // Prefer a cached watch list only when its RAH1 tail proves it belongs to
    // this freshly hashed physical disc. A legacy or damaged cache is never an
    // authorization; it falls through to a fresh RAQ1 exchange.
    int cachedCount = sbReadWatchList(prefix, startup);
    const char *cachedHash = GetWatchHash();
    if (cachedCount > 0 && cachedHash[0] != '\0' && discHashEqual(hash, cachedHash)) {
        raHashStep("8x-cached-watchlist-hash-matched");
        result = raNetTestLinkCancellable(info, sizeof(info), info2, sizeof(info2), &discCheckCancelled);
        if (result == RA_NET_CANCELLED || !checkCurrent(generation)) {
            raNetForgetPeer();
            ClearWatchList();
            return;
        }
        if (result == 1) {
            if (!checkCurrent(generation)) {
                ClearWatchList();
                return;
            }
            rememberCheck(bootPath, startup, hash, generation, 0);
            if (!checkCurrent(generation)) {
                invalidateCheck();
                raNetForgetPeer();
                ClearWatchList();
                return;
            }
            raHashStep("8x-cached-watchlist-peer-verified");
            host::ui().raNotice(_l(_STR_RA_SUPPORTED), _l(_STR_RA_START_TO_TRACK));
            return;
        }
    }

    // Missing/corrupt/legacy cache, or a cache whose peer did not answer:
    // clear it and ask the PC for a fresh list bound to the current MD5.
    ClearWatchList();
    result = raAskPCCancellable(hash, startup, prefix, info, sizeof(info), info2, sizeof(info2),
                                 &discCheckCancelled);
    if (result == RA_NET_CANCELLED || !checkCurrent(generation)) {
        raNetForgetPeer();
        ClearWatchList();
        return;
    }
    if (result == 0) {
        // A legacy PC response has no RAH1 tail. It is trusted only for this
        // live RAQ1 session (the request carried the freshly computed disc hash),
        // never as a reusable cached watch-list authorization.
        const char *watchHash = GetWatchHash();
        if (GetWatchCount() <= 0 || (watchHash[0] != '\0' && !discHashEqual(hash, watchHash))) {
            ClearWatchList();
            raHashStep("8x-disc-watch-hash-missing-or-mismatch");
            host::ui().raNotice(_l(_STR_RA_DISC_CHECK_FIRST), _l(_STR_RA_TRY_AGAIN));
            return;
        }
        if (!checkCurrent(generation)) {
            ClearWatchList();
            return;
        }
        rememberCheck(bootPath, startup, hash, generation, watchHash[0] == '\0');
        if (!checkCurrent(generation)) {
            invalidateCheck();
            raNetForgetPeer();
            ClearWatchList();
            return;
        }
        host::ui().raNotice(info[0] ? info : _l(_STR_RA_SUPPORTED),
                        info2[0] ? info2 : _l(_STR_RA_START_TO_TRACK));
    }
    else if (result == 1)
        host::ui().raNotice(_l(_STR_RA_UNKNOWN_IMAGE), hash);
    else if (result == -7)
        host::ui().raNotice(_l(_STR_RA_STILL_IDENTIFYING), _l(_STR_RA_TRY_AGAIN));
    else if (result == -8)
        host::ui().raNotice(_l(_STR_RA_NET_BUSY), _l(raNetUdpfsNotLoaded() ? _STR_RA_UDPFS_LOAD_FIRST : _STR_RA_NET_BUSY_HASH));
    else if (result == -9)
        host::ui().raNotice(_l(_STR_RA_CADUCEUS_OFFLINE), _l(_STR_RA_CADUCEUS_SIGN_IN));
    else
        host::ui().raNotice(_l(_STR_RA_PC_NO_ANSWER), _l(_STR_RA_PC_NO_ANSWER2));
}

static void discCheckWorker(void)
{
    gDiscSupport.checkWorker();
}

int discCheckBusy(void)
{
    return gDiscSupport.checkBusy();
}

int discCheckSupportDeferred(void)
{
    return gDiscSupport.checkSupportDeferred();
}

int discCheckCancel(void)
{
    return gDiscSupport.cancelCheck();
}

void discLaunch(int (*progress)(void))
{
    char bootPath[64], startup[16], currentHash[33];
    if (gDiscSupport.checkBusy()) {
        host::ui().raNotice(_l(_STR_RA_CHECK_RUNNING), NULL);
        return;
    }
    if (!gRATelemetry) {
        host::ui().raNotice(_l(_STR_RA_DISC_ENABLE), NULL);
        return;
    }
    int identity = discIdentity(bootPath, startup, progress);
    if (identity < 0) {
        if (identity != SYS_DISC_CANCELLED)
            host::ui().raNotice(_l(_STR_DISC_LAUNCH_ERR), NULL);
        return;
    }
    if (!gDiscSupport.matchesCheck(bootPath, startup)) {
        host::ui().raNotice(_l(_STR_RA_DISC_CHECK_FIRST), NULL);
        return;
    }
    // BOOT2 and serial can stay identical when a different disc revision is inserted.
    // Rehash the actual executable at launch so the check authorizes this exact image,
    // not merely a matching filename.
    int hashResult = raHashDisc(bootPath, startup, currentHash, progress);
    if (hashResult == RA_HASH_CANCELLED)
        return;
    if (hashResult < 0 || !discHashEqual(currentHash, gDiscSupport.checkedHash())) {
        ClearWatchList();
        raHashStep("8x-disc-hash-changed-before-launch");
        host::ui().raNotice(_l(_STR_RA_DISC_CHECK_FIRST), NULL);
        return;
    }
    // Prepare the physical-disc core without clearing the just-authenticated
    // in-memory watch list. RA_WL_NOT_SAVED is still a valid current-session list.
    host::launch().discCorePrepare(false);
    if (GetWatchCount() <= 0 ||
        (!gDiscSupport.checkedLegacy() && !discHashEqual(gDiscSupport.checkedHash(), GetWatchHash()))) {
        ClearWatchList();
        host::ui().raNotice(_l(_STR_RA_DISC_CHECK_FIRST), NULL);
        return;
    }

    // sbLoadWatchList() is intentionally NOT used here: it rereads the .wl file
    // and would discard a valid in-memory RAH1 list when xeRAbora reports
    // RA_WL_NOT_SAVED. Bring up only the network; this preserves the authenticated
    // list on success and the network layer clears it when tracking is unsafe.
    raLaunchNetworkUp();
    // Network bring-up clears the list when tracking is unsafe. In that case
    // continue as a normal, untracked physical-disc launch; the EE loader sees
    // zero watch entries and omits the RA telemetry modules. If a list remains,
    // it must still be bound to the exact checked image.
    if (GetWatchCount() > 0 && !gDiscSupport.checkedLegacy() &&
        !discHashEqual(gDiscSupport.checkedHash(), GetWatchHash())) {
        ClearWatchList();
        raHashStep("8x-disc-watch-hash-changed-before-launch");
        host::ui().raNotice(_l(_STR_RA_DISC_CHECK_FIRST), NULL);
        return;
    }
    if (GetWatchCount() <= 0)
        raHashStep("8x-disc-network-unavailable-untracked");

#ifdef PADEMU
    const int previousEnable = gEnablePadEmu;
    const int previousPad = gPadEmuSettings;
    const int previousMacros = gPadMacroSettings;
    unsigned int pad = 0, macros = 0;
    const bool savedPadEmu = host::launch().discPadEmuDefaults(pad, macros);
    const bool padEmuDisc = savedPadEmu && (pad & 0xFF) <= 1;
    // Never inherit the previous game's runtime PADEMU state on a disc launch.
    gEnablePadEmu = padEmuDisc ? 1 : 0;
    gPadEmuSettings = padEmuDisc ? (int)pad : 0;
    gPadMacroSettings = padEmuDisc ? (int)macros : 0;
#endif

    mmceSendGameID(startup, NULL, 0);
    host::app().deinit(NO_EXCEPTION, IO_MODE_SELECTED_ALL);
    // Keep PS2LOGO's disc-authentication path and pass the exact BOOT2 path
    // (including any ISO version suffix), not a reconstructed ;1 basename.
    sysLaunchLoaderElf(startup, "DISC_MODE", 0, NULL, 0, NULL, 1, 0, bootPath);
#ifdef PADEMU
    // A successful handoff never returns. Restore globals if the loader refuses it.
    gEnablePadEmu = previousEnable;
    gPadEmuSettings = previousPad;
    gPadMacroSettings = previousMacros;
#endif
}
