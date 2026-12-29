// the drive manager of libusbhsfs on Switch 2, included by usbhsfs_manager.c.
//
// usb:hs offers one drive after the other and tells when there's a new one, but
// not when one is unplugged. so this also looks after the drives that it has,
// and after each of their logical units, as a card reader has one per slot:
// - a disk is mounted once it has started, and a card once it's put in. if that
//   isn't possible then nothing is tried again until it was replaced.
// - a card that was taken out is unmounted, the reader stays open.
// - a drive that was unplugged is closed, it has a new ID when it comes back.
// - a drive that stopped working but is still plugged in is reset, which also
//   gives it a new ID. if that isn't possible it's kept open without being used,
//   because the drives behind it are only offered once it's taken.
//
// drives are only opened, mounted and closed by the thread that runs this. other
// threads look through the lists of drives and of their logical units, so those
// are only changed with the mutex of the manager locked.

#define MANAGER_INTERVAL        500000000ULL
#define MANAGER_QUERY_INTERVAL  1000000000ULL
#define MANAGER_FAILED_INTERVAL 5000000000ULL
#define MANAGER_RESET_INTERVAL  60000000000ULL
#define MANAGER_RESET_TIMEOUT   3000000000ULL
#define MANAGER_RESET_POLL      100000000ULL
#define MANAGER_RESET_DELAY     300000000ULL
#define MANAGER_MAX_RESETS      3
#define MANAGER_MAX_FAILED      8
#define MANAGER_MAX_USED        32

static UsbHsFsDriveContext *g_failedDrives[MANAGER_MAX_FAILED];
static u64 g_failedTick;
static s32 g_usedIds[MANAGER_MAX_USED];
static u32 g_usedCount;
static u32 g_resetCount;
static u64 g_resetTick;

static u64 usbHsFsGetElapsed(u64 tick)
{
    return armTicksToNs(armGetSystemTick() - tick);
}

/* An ID is only used once. If one is still offered after it was closed then nothing has changed since. */
static bool usbHsFsGetNewInterface(UsbHsInterface *usb_if)
{
    if (R_FAILED(usbHs2QueryAvailableInterface(usb_if))) return false;

    for(u32 i = 0; i < MANAGER_MAX_USED; i++)
    {
        if (g_usedIds[i] == usb_if->inf.ID) return false;
    }

    return true;
}

/* The interface has to stay open until the drive is back. */
static bool usbHsFsResetDrive(UsbHsFsDriveContext *drive_ctx)
{
    /* One that keeps failing isn't reset over and over. */
    if (g_resetTick && usbHsFsGetElapsed(g_resetTick) >= MANAGER_RESET_INTERVAL) g_resetCount = 0;
    if (g_resetCount >= MANAGER_MAX_RESETS || !usbHsFsScsiResetDrive(drive_ctx)) return false;

    g_resetCount++;
    g_resetTick = armGetSystemTick();

    while(usbHsFsGetElapsed(g_resetTick) < MANAGER_RESET_TIMEOUT)
    {
        UsbHsInterface usb_if = {0};
        svcSleepThread(MANAGER_RESET_POLL);

        if (usbHsFsGetNewInterface(&usb_if) && usb_if.device_desc.idVendor == drive_ctx->vid && usb_if.device_desc.idProduct == drive_ctx->pid)
        {
            svcSleepThread(MANAGER_RESET_DELAY);
            break;
        }
    }

    return true;
}

/* It has to be out of the list, and its volumes unmounted. */
static void usbHsFsCloseDrive(UsbHsFsDriveContext *drive_ctx)
{
    bool stopped = usbHsFsScsiCloseEndpoints(drive_ctx);

    if (usbHsFsScsiIsDriveConnected(drive_ctx) && (!stopped || !usbHsFsResetDrive(drive_ctx)))
    {
        for(u32 i = 0; i < MANAGER_MAX_FAILED; i++)
        {
            if (g_failedDrives[i]) continue;
            g_failedDrives[i] = drive_ctx;
            return;
        }
    }

    usbHsFsDriveDestroyContext(drive_ctx, false);
    free(drive_ctx);
}

static void usbHsFsOpenDrive(const UsbHsInterface *usb_if)
{
    UsbHsFsDriveContext **tmp_drive_ctx = NULL;

    g_usedIds[g_usedCount++ % MANAGER_MAX_USED] = usb_if->inf.ID;

    UsbHsFsDriveContext *drive_ctx = calloc(1, sizeof(UsbHsFsDriveContext));
    if (!drive_ctx) return;

    if (usbHsFsScsiOpenDrive(drive_ctx, usb_if)) drive_ctx->lun_ctx = calloc(drive_ctx->max_lun, sizeof(UsbHsFsDriveLogicalUnitContext*));

    if (drive_ctx->lun_ctx)
    {
        SCOPED_LOCK(&g_managerMutex)
        {
            tmp_drive_ctx = realloc(g_driveContexts, (g_driveCount + 1) * sizeof(UsbHsFsDriveContext*));
            if (!tmp_drive_ctx) break;

            g_driveContexts = tmp_drive_ctx;
            g_driveContexts[g_driveCount++] = drive_ctx;
        }
    }

    if (!tmp_drive_ctx) usbHsFsCloseDrive(drive_ctx);
}

static bool usbHsFsIsLogicalUnitMounted(const UsbHsFsDriveContext *drive_ctx, u8 lun)
{
    for(u8 i = 0; i < drive_ctx->lun_count; i++)
    {
        if (drive_ctx->lun_ctx[i]->lun == lun) return true;
    }

    return false;
}

/* Only the mutex of the drive has to be locked. Mounting a big drive can take a moment, nothing else has to wait for that. */
static UsbHsFsDriveLogicalUnitContext *usbHsFsMountLogicalUnit(UsbHsFsDriveContext *drive_ctx, u8 lun)
{
    UsbHsFsDriveLogicalUnitContext *lun_ctx = calloc(1, sizeof(UsbHsFsDriveLogicalUnitContext));
    if (!lun_ctx) return NULL;

    lun_ctx->drive_ctx = drive_ctx;
    lun_ctx->usb_if_id = drive_ctx->usb_if_id;
    lun_ctx->lun = lun;

    if (usbHsFsScsiStartDriveLogicalUnit(lun_ctx) && usbHsFsMountInitializeLogicalUnitFileSystemContexts(lun_ctx)) return lun_ctx;

    usbHsFsDriveDestroyLogicalUnitContext(lun_ctx, true);
    free(lun_ctx);

    return NULL;
}

/* Returns true if something was mounted or unmounted. */
static bool usbHsFsUpdateDrive(UsbHsFsDriveContext *drive_ctx)
{
    UsbHsFsDriveLogicalUnitContext *mounted[UMS_MAX_LUN] = {0};
    u32 mounted_count = 0, removed = 0;

    /* It's being used otherwise, any problem with it shows up there. */
    if (!mutexTryLock(&(drive_ctx->mutex))) return false;

    usbHsFsScsiFlushIdleDrive(drive_ctx);

    for(u8 lun = 0; lun < drive_ctx->max_lun; lun++)
    {
        bool is_mounted = usbHsFsIsLogicalUnitMounted(drive_ctx, lun);
        if (is_mounted == usbHsFsScsiCheckLogicalUnit(drive_ctx, lun)) continue;

        if (is_mounted)
        {
            removed |= BIT(lun);
            continue;
        }

        usbHs2SetGuard(true);
        UsbHsFsDriveLogicalUnitContext *lun_ctx = usbHsFsMountLogicalUnit(drive_ctx, lun);
        usbHs2SetGuard(false);

        if (lun_ctx) mounted[mounted_count++] = lun_ctx;
    }

    mutexUnlock(&(drive_ctx->mutex));

    if (!mounted_count && !removed) return false;

    /* Other threads lock them in this order as well. */
    SCOPED_LOCK(&g_managerMutex) SCOPED_LOCK(&(drive_ctx->mutex))
    {
        u8 lun_count = 0;

        for(u8 i = 0; i < drive_ctx->lun_count; i++)
        {
            UsbHsFsDriveLogicalUnitContext *lun_ctx = drive_ctx->lun_ctx[i];

            if (removed & BIT(lun_ctx->lun))
            {
                usbHsFsDriveDestroyLogicalUnitContext(lun_ctx, true);
                free(lun_ctx);
            } else {
                drive_ctx->lun_ctx[lun_count++] = lun_ctx;
            }
        }

        for(u32 i = 0; i < mounted_count; i++) drive_ctx->lun_ctx[lun_count++] = mounted[i];

        drive_ctx->lun_count = lun_count;
    }

    return true;
}

static bool usbHsFsUpdateDrives(void)
{
    bool ret = false;

    for(u32 i = 0; i < g_driveCount;)
    {
        UsbHsFsDriveContext *drive_ctx = g_driveContexts[i];
        ret |= usbHsFsUpdateDrive(drive_ctx);

        /* If this has only just happened then its volumes are unmounted the next time. */
        if (!usbHsFsScsiIsDriveGone(drive_ctx) || drive_ctx->lun_count)
        {
            i++;
            continue;
        }

        /* Another thread may still have to notice that its volume is gone, with the mutex of the drive locked. */
        SCOPED_LOCK(&g_managerMutex) SCOPED_LOCK(&(drive_ctx->mutex))
        {
            g_driveCount--;
            memmove(&(g_driveContexts[i]), &(g_driveContexts[i + 1]), (g_driveCount - i) * sizeof(UsbHsFsDriveContext*));
        }

        usbHsFsCloseDrive(drive_ctx);
    }

    return ret;
}

/* These are only kept until they're unplugged. */
static void usbHsFsUpdateFailedDrives(bool close)
{
    if (!close && usbHsFsGetElapsed(g_failedTick) < MANAGER_FAILED_INTERVAL) return;
    g_failedTick = armGetSystemTick();

    for(u32 i = 0; i < MANAGER_MAX_FAILED; i++)
    {
        UsbHsFsDriveContext *drive_ctx = g_failedDrives[i];
        if (!drive_ctx || (!close && usbHsFsScsiIsDriveConnected(drive_ctx))) continue;

        g_failedDrives[i] = NULL;
        usbHsFsDriveDestroyContext(drive_ctx, false);
        free(drive_ctx);
    }
}

static void usbHsFsRunDriveManager(void)
{
    Waiter thread_exit_waiter = waiterForUEvent(&g_usbDriveManagerThreadExitEvent);
    Waiter usb_if_state_change_waiter = waiterForEvent(g_usbInterfaceStateChangeEvent);
    u64 query_tick = 0;

    while(true)
    {
        UsbHsInterface usb_if = {0};
        bool opened = false;

        /* The event could be missed while a drive is reset, so it isn't relied on. */
        if (!query_tick || usbHsFsGetElapsed(query_tick) >= MANAGER_QUERY_INTERVAL)
        {
            query_tick = armGetSystemTick();
            opened = usbHsFsGetNewInterface(&usb_if);
        }

        if (opened)
        {
            usbHs2SetGuard(true);
            do usbHsFsOpenDrive(&usb_if); while(usbHsFsGetNewInterface(&usb_if));
        }

        bool updated = usbHsFsUpdateDrives();
        if (opened) usbHs2SetGuard(false);

        usbHsFsUpdateFailedDrives(false);

        if (updated)
        {
            SCOPED_LOCK(&g_managerMutex)
            {
                ueventSignal(&g_usbStatusChangeEvent);
                usbHsFsExecutePopulateCallback();
            }
        }

        s32 idx = 0;
        Result rc = waitMulti(&idx, MANAGER_INTERVAL, thread_exit_waiter, usb_if_state_change_waiter);
        if (R_SUCCEEDED(rc))
        {
            if (idx == 0) break;
            eventClear(g_usbInterfaceStateChangeEvent);
            query_tick = 0;
        }
    }

    /* usbHsFsExit() doesn't hold the mutex while it waits for this thread, and other threads may be waiting for a drive with it. */
    SCOPED_LOCK(&g_managerMutex)
    {
        while(g_driveCount)
        {
            UsbHsFsDriveContext *drive_ctx = g_driveContexts[--g_driveCount];
            SCOPED_LOCK(&(drive_ctx->mutex)) usbHsFsDriveDestroyContext(drive_ctx, true);
            free(drive_ctx);
        }
    }

    usbHsFsUpdateFailedDrives(true);

    /* The IDs are only good for as long as usb:hs is open. */
    memset(g_usedIds, 0, sizeof(g_usedIds));
    g_usedCount = 0;
    g_failedTick = 0;
    g_resetCount = 0;
    g_resetTick = 0;
}
