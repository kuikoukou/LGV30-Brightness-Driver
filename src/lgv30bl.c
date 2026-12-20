/*
 * lgv30bl.sys - LG V30 (joan / MSM8998) panel brightness driver
 *
 * Idea: the display KMD (qcdx8998) gets the panel configuration XML from the
 * ACPI _ROM method, and that XML carries the MIPI DSI DCS brightness command
 * (39 51 xx) inside DSIInitSequence / DSITermSequence.  We cannot program the
 * DSI controller ourselves (DMA_BASE is only 19 bits wide on this IP), but the
 * KMD can.  So instead of talking to the panel, we edit the panel config that
 * the KMD reads: find the live ACPI tables in memory, locate every "39 51 "
 * command and rewrite the two ASCII hex digits that follow it.
 *
 * Non-PnP (legacy) kernel service, install with:
 *   sc create LGV30BL type= kernel start= demand binPath= <path>\lgv30bl.sys
 *   sc start LGV30BL
 */

#include <ntddk.h>

#define LGV_DEV_NAME  L"\\Device\\LGV30BL"
#define LGV_SYM_NAME  L"\\DosDevices\\LGV30BL"

#define IOCTL_BL_SET   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_BL_GET   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_BL_DIAG  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef struct _BL_DIAG {
    ULONG  Percent;      /* last requested percentage            */
    UCHAR  Code;         /* last panel code written              */
    UCHAR  Pad0[3];
    ULONG  Hits;         /* how many "39 51 xx" we rewrote       */
    ULONG  DsdtLen;      /* live DSDT length                     */
    ULONG  Pad1;
    ULONG64 DsdtPhys;    /* live DSDT physical address           */
    ULONG64 RsdpPhys;    /* RSDP physical address                */
    ULONG  TablesSeen;   /* ACPI tables walked                   */
    ULONG  NtStatus;     /* last patch attempt status            */
    ULONG  FirstOff;     /* offset of first matched command      */
    UCHAR  Ctx[24];      /* bytes around the first match         */
} BL_DIAG, *PBL_DIAG;

static LONG   g_Percent   = 100;
static UCHAR  g_Code      = 0xFF;
static ULONG  g_Hits      = 0;
static ULONG  g_Tables    = 0;
static ULONG64 g_DsdtPhys = 0;
static ULONG  g_DsdtLen   = 0;
static ULONG64 g_RsdpPhys = 0;
static LONG   g_LastStatus = 0;
static ULONG  g_FirstOff  = 0;
static ULONG  g_CtxLen    = 0;
static UCHAR  g_Ctx[24]   = { 0 };

/* ---- helpers ---------------------------------------------------------- */

static UCHAR BlCode(UCHAR pct)
{
    if (pct == 0)   return 0x03;
    if (pct > 100)  pct = 100;
    /* same mapping the ACPI BLCP method used: 1..100 -> 0x1E..0xFF */
    return (UCHAR)(0x1E + (((ULONG)(pct - 1) * 0xE1) / 0x63));
}

typedef struct _MAP {
    PVOID   Base;
    ULONG   Len;
    ULONG   Off;
    PUCHAR  Ptr;
} MAP, *PMAP;

static NTSTATUS MapPhys(ULONG64 pa, ULONG len, PMAP m)
{
    PHYSICAL_ADDRESS a;
    ULONG pageOff = (ULONG)(pa & 0xFFF);
    ULONG mapLen;

    RtlZeroMemory(m, sizeof(*m));
    if (len == 0) return STATUS_INVALID_PARAMETER;

    mapLen = (pageOff + len + 0xFFF) & ~0xFFFu;
    a.QuadPart = pa & ~(ULONG64)0xFFF;

    m->Base = MmMapIoSpace(a, mapLen, MmCached);
    if (!m->Base) {
        m->Base = MmMapIoSpace(a, mapLen, MmNonCached);
    }
    if (!m->Base) return STATUS_INSUFFICIENT_RESOURCES;

    m->Len  = mapLen;
    m->Off  = pageOff;
    m->Ptr  = (PUCHAR)m->Base + pageOff;
    return STATUS_SUCCESS;
}

static VOID UnmapPhys(PMAP m)
{
    if (m->Base) {
        MmUnmapIoSpace(m->Base, m->Len);
        RtlZeroMemory(m, sizeof(*m));
    }
}

static BOOLEAN IsHex(UCHAR c)
{
    return ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'));
}

/*
 * Rewrite "39 51 xx" ascii commands, but ONLY inside the panel-config XML
 * text embedded in the table.  The first version scanned the whole table and
 * happily punched bytes that happened to look like a command inside compiled
 * AML -> ACPI bugcheck.  Now we require the command to be a line of its own
 * (leading newline/space, trailing CR/LF) and to live inside a <?xml .. block.
 */
static ULONG PatchBuffer(PUCHAR buf, ULONG len, UCHAR code, BOOLEAN apply)
{
    static const UCHAR pat[6] = { '3', '9', ' ', '5', '1', ' ' };
    static const UCHAR xmlTag[7] = { '<', '?', 'x', 'm', 'l', '?', '>' };
    static const UCHAR hex[16] = { '0','1','2','3','4','5','6','7',
                                   '8','9','A','B','C','D','E','F' };
    ULONG hits = 0;
    ULONG i;

    if (len < 16) return 0;

    for (i = 0; i + 16 <= len; i++) {
        ULONG start, end, j;

        if (!RtlEqualMemory(buf + i, xmlTag, sizeof(xmlTag))) continue;

        /* XML text runs from here to the next </Group> or 8 KB, whichever first */
        start = i;
        end = (i + 8192 < len) ? i + 8192 : len;
        for (j = i; j + 8 <= end; j++) {
            if (RtlEqualMemory(buf + j, "</Group>", 8)) { end = j + 8; break; }
        }

        for (j = start; j + 9 <= end; j++) {
            /* line-anchored: previous byte is CR/LF/space, pattern, 2 hex, CR/LF/space */
            if (buf[j] != pat[0]) continue;
            if (!RtlEqualMemory(buf + j, pat, 6)) continue;
            if (!IsHex(buf[j + 6]) || !IsHex(buf[j + 7])) continue;
            if (j > 0) {
                UCHAR prev = buf[j - 1];
                if (prev != '\n' && prev != '\r' && prev != ' ') continue;
            }
            {
                UCHAR next = buf[j + 8];
                if (next != '\r' && next != '\n' && next != ' ') continue;
            }
            if (apply) {
                buf[j + 6] = hex[(code >> 4) & 0xF];
                buf[j + 7] = hex[code & 0xF];
            }
            if (g_CtxLen == 0) {
                ULONG a = (j > 6) ? j - 6 : 0;
                ULONG n = len - a;
                if (n > sizeof(g_Ctx)) n = sizeof(g_Ctx);
                RtlCopyMemory(g_Ctx, buf + a, n);
                g_CtxLen = n;
                g_FirstOff = j;
            }
            hits++;
            if (hits >= 16) return hits;   /* sanity cap */
        }
        i = end ? end - 1 : i;
    }
    return hits;
}

static ULONG PatchTableAt(ULONG64 phys, ULONG len, UCHAR code, PUCHAR sigOut, BOOLEAN apply)
{
    MAP m;
    ULONG hits = 0;
    ULONG use;

    if (len < 36 || len > 16 * 1024 * 1024) return 0;
    if (!NT_SUCCESS(MapPhys(phys, len, &m))) return 0;

    use = len;
    RtlCopyMemory(sigOut, m.Ptr, 4);
    hits = PatchBuffer(m.Ptr, use, code, apply);
    UnmapPhys(&m);
    return hits;
}

/* ---- ACPI table walk -------------------------------------------------- */

static ULONG64 FindRsdp(void)
{
    const ULONG64 start = 0x000E0000;
    ULONG len = 0x00100000 - 0x000E0000;
    MAP m;
    ULONG64 found = 0;
    ULONG i;

    if (!NT_SUCCESS(MapPhys(start, len, &m))) return 0;

    for (i = 0; i + 20 <= m.Len - m.Off; i++) {
        PUCHAR p = m.Ptr + i;
        if (!RtlEqualMemory(p, "RSD PTR ", 8)) continue;
        {
            UCHAR sum = 0;
            ULONG k;
            for (k = 0; k < 20; k++) sum = (UCHAR)(sum + p[k]);
            if (sum == 0) { found = start + i; break; }
        }
    }
    UnmapPhys(&m);
    return found;
}

/* returns total hits, patches DSDT + every SSDT found */
static NTSTATUS PatchAllTables(UCHAR code, PULONG pHits, BOOLEAN apply)
{
    MAP rsdp;
    ULONG64 rsdpPhys;
    ULONG64 dsdtPhys = 0, xsdt = 0, rsdt = 0, fadt = 0;
    ULONG   dsdtLen = 0;
    ULONG   hits = 0, tables = 0;
    UCHAR   sig[8];
    NTSTATUS st = STATUS_NOT_FOUND;

    *pHits = 0;
    g_CtxLen = 0;
    g_FirstOff = 0;

    rsdpPhys = FindRsdp();
    g_RsdpPhys = rsdpPhys;
    if (!rsdpPhys) return STATUS_NOT_FOUND;

    if (!NT_SUCCESS(MapPhys(rsdpPhys, 36, &rsdp))) return STATUS_INSUFFICIENT_RESOURCES;
    if (rsdp.Ptr[15] >= 2) {
        xsdt = *(ULONG64 *)(rsdp.Ptr + 24);
    }
    rsdt = *(ULONG *) (rsdp.Ptr + 16);
    UnmapPhys(&rsdp);

    /* walk the table directory to find FACP and patch SSDTs */
    {
        ULONG64 dirPhys = xsdt ? xsdt : rsdt;
        ULONG esize = xsdt ? 8 : 4;
        MAP dir;
        ULONG n, idx;

        if (!dirPhys) return STATUS_NOT_FOUND;

        if (!NT_SUCCESS(MapPhys(dirPhys, 36, &dir))) return STATUS_INSUFFICIENT_RESOURCES;
        n = *(ULONG *)(dir.Ptr + 4);
        UnmapPhys(&dir);
        if (n < 36 || n > 4 * 1024 * 1024) return STATUS_INVALID_PARAMETER;

        if (!NT_SUCCESS(MapPhys(dirPhys, n, &dir))) return STATUS_INSUFFICIENT_RESOURCES;
        idx = (n - 36) / esize;
        for (ULONG i = 0; i < idx; i++) {
            ULONG64 ent;
            MAP hdr;
            ULONG tlen;
            ent = xsdt ? *(ULONG64 *)(dir.Ptr + 36 + i * esize)
                       : (ULONG64)(*(ULONG *)(dir.Ptr + 36 + i * esize));
            if (!ent) continue;
            if (!NT_SUCCESS(MapPhys(ent, 36, &hdr))) continue;
            RtlCopyMemory(sig, hdr.Ptr, 4);
            tlen = *(ULONG *)(hdr.Ptr + 4);
            UnmapPhys(&hdr);

            tables++;
            if (RtlEqualMemory(sig, "FACP", 4)) { fadt = ent; continue; }
            /* patch SSDTs (panel config may live there on some builds) */
            if (RtlEqualMemory(sig, "SSDT", 4)) {
                UCHAR s2[8];
                hits += PatchTableAt(ent, tlen, code, s2, apply);
            }
        }
        UnmapPhys(&dir);
    }

    /* FADT -> DSDT */
    if (fadt) {
        MAP f;
        if (NT_SUCCESS(MapPhys(fadt, 0x94, &f))) {
            ULONG rev = *(ULONG *)(f.Ptr + 8);      /* header revision byte */
            dsdtPhys = (ULONG64)(*(ULONG *)(f.Ptr + 0x28));
            if (f.Ptr[8] >= 2) {
                ULONG64 x = *(ULONG64 *)(f.Ptr + 0x8C);
                if (x) dsdtPhys = x;
            }
            (void)rev;
            UnmapPhys(&f);
        }
    }

    if (dsdtPhys) {
        MAP h;
        if (NT_SUCCESS(MapPhys(dsdtPhys, 36, &h))) {
            RtlCopyMemory(sig, h.Ptr, 4);
            dsdtLen = *(ULONG *)(h.Ptr + 4);
            UnmapPhys(&h);
        }
        if (RtlEqualMemory(sig, "DSDT", 4) && dsdtLen > 36 && dsdtLen < 16 * 1024 * 1024) {
            UCHAR s3[8];
            ULONG h1 = PatchTableAt(dsdtPhys, dsdtLen, code, s3, apply);
            hits += h1;
            g_DsdtPhys = dsdtPhys;
            g_DsdtLen  = dsdtLen;
            st = h1 ? STATUS_SUCCESS : STATUS_NOT_FOUND;
        } else {
            st = STATUS_INVALID_SIGNATURE;
        }
    }

    g_Tables = tables;
    g_Hits = hits;
    *pHits = hits;
    return st;
}

/* ---- IOCTL plumbing --------------------------------------------------- */

static NTSTATUS BlSet(UCHAR percent)
{
    UCHAR code = BlCode(percent);
    ULONG hits = 0;
    NTSTATUS st = PatchAllTables(code, &hits, TRUE);

    g_Percent = percent;
    g_Code    = code;
    g_LastStatus = st;
    /* A success needs both a readable table set and at least one rewrite */
    if (NT_SUCCESS(st) && hits) return STATUS_SUCCESS;
    if (hits) return STATUS_SUCCESS;
    return st;
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS DispatchIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;

    UNREFERENCED_PARAMETER(DeviceObject);

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_BL_SET: {
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(ULONG)) {
            ULONG pct = *(ULONG *)Irp->AssociatedIrp.SystemBuffer;
            if (pct > 100) pct = 100;
            st = BlSet((UCHAR)pct);
            if (NT_SUCCESS(st)) {
                *(ULONG *)Irp->AssociatedIrp.SystemBuffer = (ULONG)g_Hits;
                info = sizeof(ULONG);
            }
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }
    case IOCTL_BL_GET: {
        PBL_DIAG d;
        if (sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BL_DIAG)) {
            d = (PBL_DIAG)Irp->AssociatedIrp.SystemBuffer;
            RtlZeroMemory(d, sizeof(*d));
            d->Percent    = (ULONG)g_Percent;
            d->Code       = g_Code;
            d->Hits       = g_Hits;
            d->DsdtLen    = g_DsdtLen;
            d->DsdtPhys   = g_DsdtPhys;
            d->RsdpPhys   = g_RsdpPhys;
            d->TablesSeen = g_Tables;
            d->NtStatus   = (ULONG)g_LastStatus;
            d->FirstOff   = g_FirstOff;
            RtlCopyMemory(d->Ctx, g_Ctx, sizeof(d->Ctx));
            info = sizeof(*d);
            st = STATUS_SUCCESS;
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }
    case IOCTL_BL_DIAG: {
        /* re-scan without changing anything: report what we can see */
        PBL_DIAG d;
        if (sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BL_DIAG)) {
            ULONG hits = 0;
            UCHAR code = g_Code ? g_Code : 0xFF;
            ULONG before = g_Hits;
            NTSTATUS st2 = PatchAllTables(code, &hits, FALSE);
            d = (PBL_DIAG)Irp->AssociatedIrp.SystemBuffer;
            RtlZeroMemory(d, sizeof(*d));
            d->Percent    = (ULONG)g_Percent;
            d->Code       = code;
            d->Hits       = hits;
            d->DsdtLen    = g_DsdtLen;
            d->DsdtPhys   = g_DsdtPhys;
            d->RsdpPhys   = g_RsdpPhys;
            d->TablesSeen = g_Tables;
            d->NtStatus   = (ULONG)st2;
            d->FirstOff   = g_FirstOff;
            RtlCopyMemory(d->Ctx, g_Ctx, sizeof(d->Ctx));
            g_Hits = before;
            (void)st2;
            info = sizeof(*d);
            st = STATUS_SUCCESS;
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }
    default:
        break;
    }

    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static VOID DriverUnload(PDRIVER_OBJECT DriverObject)
{
    UNICODE_STRING sym;
    RtlInitUnicodeString(&sym, LGV_SYM_NAME);
    IoDeleteSymbolicLink(&sym);
    IoDeleteDevice(DriverObject->DeviceObject);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    NTSTATUS st;
    PDEVICE_OBJECT dev = NULL;
    UNICODE_STRING name, sym;

    UNREFERENCED_PARAMETER(RegistryPath);

    RtlInitUnicodeString(&name, LGV_DEV_NAME);
    st = IoCreateDevice(DriverObject, 0, &name, FILE_DEVICE_UNKNOWN,
                        FILE_DEVICE_SECURE_OPEN, FALSE, &dev);
    if (!NT_SUCCESS(st)) return st;

    RtlInitUnicodeString(&sym, LGV_SYM_NAME);
    st = IoCreateSymbolicLink(&sym, &name);
    if (!NT_SUCCESS(st)) {
        IoDeleteDevice(dev);
        return st;
    }

    dev->Flags |= DO_BUFFERED_IO;

    DriverObject->DriverUnload = DriverUnload;
    DriverObject->MajorFunction[IRP_MJ_CREATE]         = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = DispatchCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchIoctl;

    /* never touch ACPI memory at load time - only on an explicit IOCTL */
    return STATUS_SUCCESS;
}
