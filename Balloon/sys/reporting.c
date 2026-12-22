#include "precomp.h"

#define REPORT_BYTES  (8UL * 1024 * 1024)
#define REPORT_RANGES 128

BOOLEAN BalloonReportingConfigured(PDEVICE_CONTEXT ctx)
{
    DECLARE_CONST_UNICODE_STRING(enableName, L"PageReportingEnabled");
    DECLARE_CONST_UNICODE_STRING(orderName, L"PageReportingOrder");
    WDFKEY key;
    ULONG enabled = 0;
    NTSTATUS status;

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &key)))
    {
        return FALSE;
    }
    WdfRegistryQueryULong(key, &enableName, &enabled);
    status = WdfRegistryQueryULong(key, &orderName, &ctx->ReportOrder);
    WdfRegistryClose(key);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND)
    {
        ctx->ReportOrder = 9;
    }
    else if (!NT_SUCCESS(status))
    {
        return FALSE;
    }
    return enabled == 1 && ctx->ReportOrder <= 10;
}

static VOID BalloonReleaseReport(PDEVICE_CONTEXT ctx)
{
    if (ctx->ReportMdl)
    {
        MmFreePagesFromMdl(ctx->ReportMdl);
        ExFreePool(ctx->ReportMdl);
        ctx->ReportMdl = NULL;
    }
}

VOID BalloonStopReporting(PDEVICE_CONTEXT ctx)
{
    DECLARE_CONST_UNICODE_STRING(name, L"LastCompletedPages");
    WDFKEY key;

    BalloonReleaseReport(ctx);
    if (ctx->ReportRanges)
    {
        ExFreePool(ctx->ReportRanges);
        ctx->ReportRanges = NULL;
        if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(WdfGetDriver(),
                                                          KEY_SET_VALUE,
                                                          WDF_NO_OBJECT_ATTRIBUTES,
                                                          &key)))
        {
            // Count acknowledged pages, including repeats, not host reclaim.
            WdfRegistryAssignValue(key, &name, REG_QWORD, sizeof(ctx->CompletedPages), &ctx->CompletedPages);
            WdfRegistryClose(key);
        }
    }
}

// Walk bounded address windows so the allocator cannot keep returning
// the same small set of pages. A stale map only limits allocation requests.
static BOOLEAN NextWindow(PDEVICE_CONTEXT ctx, PPHYSICAL_ADDRESS low, PPHYSICAL_ADDRESS high)
{
    PPHYSICAL_MEMORY_RANGE range;
    LONGLONG bytes;

    if (!ctx->ReportRanges)
    {
        ctx->ReportRanges = MmGetPhysicalMemoryRanges();
        if (!ctx->ReportRanges)
        {
            return FALSE;
        }
        ctx->RangeIndex = 0;
        ctx->RangeOffset = 0;
        ctx->CompletedPages = 0;
    }
    range = &ctx->ReportRanges[ctx->RangeIndex];
    bytes = min(REPORT_BYTES, range->NumberOfBytes.QuadPart - ctx->RangeOffset);
    if (bytes <= 0)
    {
        return FALSE;
    }
    low->QuadPart = range->BaseAddress.QuadPart + ctx->RangeOffset;
    high->QuadPart = low->QuadPart + bytes - 1;
    ctx->RangeOffset += bytes;
    if (ctx->RangeOffset == range->NumberOfBytes.QuadPart)
    {
        ctx->RangeOffset = 0;
        if (!ctx->ReportRanges[++ctx->RangeIndex].NumberOfBytes.QuadPart)
        {
            ctx->RangeIndex = 0;
        }
    }
    return TRUE;
}

// Only the passive-level balloon worker accesses this queue. Keep ownership
// across polls, even if the host stalls, until completion or device reset.
VOID BalloonReportPages(WDFOBJECT device)
{
    PDEVICE_CONTEXT ctx = GetDeviceContext(device);
    PHYSICAL_ADDRESS low = {0}, high, skip = {0};
    ULONG chunk = 1UL << ctx->ReportOrder;
    ULONG flags = MM_DONT_ZERO_ALLOCATION | MM_ALLOCATE_NO_WAIT;
    ULONG pages, i, count = 0;
    unsigned int len;
    PPFN_NUMBER pfns;
    VIO_SG ranges[REPORT_RANGES];

    if (ctx->ReportMdl)
    {
        if (virtqueue_get_buf(ctx->ReportQueue, &len) != ctx->ReportMdl)
        {
            return;
        }
        ctx->CompletedPages += ctx->PendingPages;
        BalloonReleaseReport(ctx);
    }
#ifndef BALLOON_INFLATE_IGNORE_LOWMEM
    if (!ctx->evLowMem || IsLowMemory(device))
    {
        return;
    }
#endif
    if (ctx->SurpriseRemoval || !NextWindow(ctx, &low, &high))
    {
        return;
    }
    ctx->PendingPages = 0;
    if (chunk > 1)
    {
        skip.QuadPart = (LONGLONG)chunk << PAGE_SHIFT;
        flags |= MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS;
        if (skip.QuadPart >= 2 * 1024 * 1024)
        {
            flags |= MM_ALLOCATE_FAST_LARGE_PAGES;
        }
    }
    ctx->ReportMdl = MmAllocatePagesForMdlEx(low, high, skip, REPORT_BYTES, MmCached, flags);
    if (!ctx->ReportMdl)
    {
        return;
    }
    pages = MmGetMdlByteCount(ctx->ReportMdl) >> PAGE_SHIFT;
    pfns = MmGetMdlPfnArray(ctx->ReportMdl);
    for (i = 0; i < pages && count < REPORT_RANGES;)
    {
        ULONG start = i++;
        ULONG aligned, end;
        while (i < pages && pfns[i] == pfns[i - 1] + 1)
        {
            ++i;
        }
        aligned = start + (ULONG)((0 - pfns[start]) & (chunk - 1));
        if (aligned >= i)
        {
            continue;
        }
        end = i - ((i - aligned) & (chunk - 1));
        if (end > aligned)
        {
            ranges[count].physAddr.QuadPart = (LONGLONG)pfns[aligned] << PAGE_SHIFT;
            ctx->PendingPages += end - aligned;
            ranges[count++].length = (end - aligned) << PAGE_SHIFT;
        }
    }
    if (!count || virtqueue_add_buf(ctx->ReportQueue, ranges, 0, count, ctx->ReportMdl, NULL, 0) < 0)
    {
        BalloonReleaseReport(ctx);
        return;
    }
    virtqueue_kick(ctx->ReportQueue);
}
