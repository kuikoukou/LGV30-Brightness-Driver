/*
 * lgv30bl.sys - LG V30 (joan / MSM8998) panel brightness driver  v2
 *
 * The display KMD (qcdx8998) reads the panel configuration XML through the
 * ACPI _ROM method.  That XML carries the MIPI DSI DCS brightness command
 * ("39 51 xx") inside DSIInit / DSITerm sequences.  We cannot program the DSI
 * controller from a side driver on this IP, but the KMD can - so we rewrite the
 * two ascii hex digits of that command in the live copy of the tables.
 *
 * v1 walked the ACPI tables from the RSDP at 0xE0000 (x86 assumption) and took
 * a synchronous external abort on this ARM64 firmware, which bugchecked the
 * machine.  v2 never touches address space that may be MMIO: it asks the
 * memory manager for the real RAM ranges (MmGetPhysicalMemoryRanges) and reads
 * them with MmCopyMemory, which cannot crash.  Writes are limited to the single
 * 4 KB page that actually contains the matched command.
 *
 * Load:  sc create LGV30BL type= kernel start= demand binPath= ...\lgv30bl.sys
 */

#include <ntddk.h>

#define LGV_DEV_NAME  L"\\Device\\LGV30BL"
#define LGV_SYM_NAME  L"\\DosDevices\\LGV30BL"

#define IOCTL_BL_SET   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_BL_SCAN  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_BL_GET   CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define BL_CHUNK   (2 * 1024 * 1024)
#define BL_OVERLAP 48
#define BL_MAX_MATCH 8
#define BL_TAG     'bBVL'

typedef struct _BL_DIAG {
    ULONG  Percent;
    UCHAR  Code;
    UCHAR  Applied;          /* 1 = bytes were written */
    UCHAR  Pad0[2];
    ULONG  Hits;             /* matched commands */
    ULONG  Ranges;           /* physical ram ranges seen */
    ULONG  ScannedMB;        /* megabytes actually read */
    ULONG  Status;           /* ntstatus of last operation */
    ULONG  XmlBlocks;        /* how many panel xml blocks found */
    ULONG  FirstOff;         /* offset inside first xml block */
    UCHAR  Ctx[24];          /* bytes around first match */
    ULONG64 MatchPhys[BL_MAX_MATCH];
} BL_DIAG, *PBL_DIAG;

static LONG   g_Percent = 100;
static UCHAR  g_Code    = 0xFF;
static UCHAR  g_Applied = 0;
static ULONG  g_Hits    = 0;
static ULONG  g_Ranges  = 0;
static ULONG  g_Scanned = 0;
static ULONG  g_Status  = 0;
static ULONG  g_Xml     = 0;
static ULONG  g_FirstOff = 0;
static UCHAR  g_Ctx[24] = { 0 };
static ULONG64 g_Match[BL_MAX_MATCH] = { 0 };

static UCHAR BlCode(UCHAR pct)
{
    if (pct == 0)  return 0x03;
    if (pct > 100) pct = 100;
    return (UCHAR)(0x1E + (((ULONG)(pct - 1) * 0xE1) / 0x63));
}

static BOOLEAN IsHex(UCHAR c)
{
    return ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'));
}

/* write two ascii chars into a physical address, page by page */
static BOOLEAN WritePhysByte2(ULONG64 phys, UCHAR c0, UCHAR c1)
{
    PHYSICAL_ADDRESS pa;
    PVOID map;
    ULONG off = (ULONG)(phys & 0xFFF);
    BOOLEAN ok = FALSE;

    if (off + 2 > 0x1000) return FALSE;      /* never straddle a page */

    pa.QuadPart = phys & ~(ULONG64)0xFFF;
    map = MmMapIoSpace(pa, 0x1000, MmNonCached);
    if (!map) map = MmMapIoSpace(pa, 0x1000, MmCached);
    if (!map) return FALSE;

    ((PUCHAR)map)[off]     = c0;
    ((PUCHAR)map)[off + 1] = c1;
    KeMemoryBarrier();
    ok = TRUE;
    MmUnmapIoSpace(map, 0x1000);
    return ok;
}

/*
 * Scan one chunk of physical memory.  Returns number of matches.
 * When apply is TRUE the matched commands are rewritten in place.
 */
static ULONG ScanChunk(PUCHAR buf, ULONG len, ULONG64 base,
                       UCHAR code, BOOLEAN apply, PULONG pXml)
{
    static const UCHAR xmlTag[7]  = { '<', '?', 'x', 'm', 'l', '?', '>' };
    static const UCHAR nameTag[]  = "<PanelName>SW43402";
    static const UCHAR pat[6]     = { '3', '9', ' ', '5', '1', ' ' };
    static const UCHAR hex[16]    = { '0','1','2','3','4','5','6','7',
                                      '8','9','A','B','C','D','E','F' };
    ULONG hits = 0;
    ULONG i;

    if (len < 32) return 0;

    for (i = 0; i + sizeof(xmlTag) <= len; i++) {
        ULONG start, end, j;

        if (!RtlEqualMemory(buf + i, xmlTag, sizeof(xmlTag))) continue;

        start = i;
        end = (i + 8192 < len) ? i + 8192 : len;
        for (j = i; j + 8 <= end; j++) {
            if (RtlEqualMemory(buf + j, "</Group>", 8)) { end = j + 8; break; }
        }

        /* make sure this really is our panel block */
        {
            BOOLEAN mine = FALSE;
            ULONG k;
            for (k = start; k + sizeof(nameTag) - 1 <= end; k++) {
                if (RtlEqualMemory(buf + k, nameTag, sizeof(nameTag) - 1)) { mine = TRUE; break; }
            }
            if (!mine) { i = end - 1; continue; }
        }
        (*pXml)++;

        for (j = start; j + 9 <= end; j++) {
            UCHAR prev, next;
            ULONG64 phys;

            if (buf[j] != pat[0]) continue;
            if (!RtlEqualMemory(buf + j, pat, 6)) continue;
            if (!IsHex(buf[j + 6]) || !IsHex(buf[j + 7])) continue;

            prev = (j > 0) ? buf[j - 1] : '\n';
            next = buf[j + 8];
            if (prev != '\n' && prev != '\r' && prev != ' ') continue;
            if (next != '\r' && next != '\n' && next != ' ') continue;

            /* skip if the match would be cut by the chunk (re-seen next chunk) */
            if (j + 9 >= len) continue;

            phys = base + j + 6;
            if (hits == 0 && g_Xml == 1) {
                ULONG a = (j > 6) ? j - 6 : 0;
                ULONG n = (len - a > sizeof(g_Ctx)) ? sizeof(g_Ctx) : (len - a);
                RtlCopyMemory(g_Ctx, buf + a, n);
                g_FirstOff = j;
            }
            if (hits < BL_MAX_MATCH) g_Match[hits] = phys;

            if (apply) {
                WritePhysByte2(phys, hex[(code >> 4) & 0xF], hex[code & 0xF]);
            }
            hits++;
            if (hits >= BL_MAX_MATCH) return hits;
        }
        i = (end > 0) ? end - 1 : i;
    }
    return hits;
}

static NTSTATUS BlDo(BOOLEAN apply, UCHAR code, PULONG pHits)
{
    PPHYSICAL_MEMORY_RANGE ranges;
    PUCHAR buf = NULL;
    ULONG nRanges = 0, i;
    ULONG hits = 0, scannedMB = 0;
    ULONG64 scanned = 0;
    NTSTATUS st = STATUS_SUCCESS;

    *pHits = 0;
    g_Xml = 0;
    g_Hits = 0;
    g_FirstOff = 0;
    RtlZeroMemory(g_Ctx, sizeof(g_Ctx));
    RtlZeroMemory(g_Match, sizeof(g_Match));

    ranges = MmGetPhysicalMemoryRanges();
    if (!ranges) { g_Status = STATUS_INSUFFICIENT_RESOURCES; return STATUS_INSUFFICIENT_RESOURCES; }

    buf = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, BL_CHUNK, BL_TAG);
    if (!buf) {
        ExFreePool(ranges);
        g_Status = STATUS_INSUFFICIENT_RESOURCES;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    for (i = 0; ranges[i].BaseAddress.QuadPart || ranges[i].NumberOfBytes.QuadPart; i++) {
        ULONG64 base = ranges[i].BaseAddress.QuadPart;
        ULONG64 len  = ranges[i].NumberOfBytes.QuadPart;
        ULONG64 off  = 0;

        nRanges++;
        if (len == 0) continue;

        while (off < len) {
            ULONG want = (ULONG)((len - off > BL_CHUNK) ? BL_CHUNK : (len - off));
            MM_COPY_ADDRESS src;
            SIZE_T got = 0;
            NTSTATUS rs;

            src.PhysicalAddress.QuadPart = base + off;
            rs = MmCopyMemory(buf, src, want, MM_COPY_MEMORY_PHYSICAL, &got);
            if (NT_SUCCESS(rs) && got >= 32) {
                ULONG h = ScanChunk(buf, (ULONG)got, base + off, code, apply, &g_Xml);
                hits += h;
                scanned += got;
                scannedMB += (ULONG)(got >> 20);
                if (hits >= BL_MAX_MATCH) break;
            } else {
                st = rs;
            }

            if (want <= BL_OVERLAP) break;
            off += want - BL_OVERLAP;
        }
        if (hits >= BL_MAX_MATCH) break;
        if (scanned > (ULONG64)8 * 1024 * 1024 * 1024) break;
    }

    ExFreePool(buf);
    ExFreePool(ranges);

    g_Hits   = hits;
    g_Ranges = nRanges;
    g_Scanned = scannedMB;
    g_Status = (ULONG)st;
    g_Applied = apply ? 1 : 0;
    *pHits = hits;
    return hits ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static VOID FillDiag(PBL_DIAG d)
{
    RtlZeroMemory(d, sizeof(*d));
    d->Percent  = (ULONG)g_Percent;
    d->Code     = g_Code;
    d->Applied  = g_Applied;
    d->Hits     = g_Hits;
    d->Ranges   = g_Ranges;
    d->ScannedMB = g_Scanned;
    d->Status   = g_Status;
    d->XmlBlocks = g_Xml;
    d->FirstOff = g_FirstOff;
    RtlCopyMemory(d->Ctx, g_Ctx, sizeof(d->Ctx));
    RtlCopyMemory(d->MatchPhys, g_Match, sizeof(d->MatchPhys));
}

static NTSTATUS DispatchIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;
    ULONG code = sp->Parameters.DeviceIoControl.IoControlCode;

    UNREFERENCED_PARAMETER(DeviceObject);

    if (code == IOCTL_BL_SET) {
        if (sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(ULONG) &&
            sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BL_DIAG)) {
            ULONG pct = *(ULONG *)Irp->AssociatedIrp.SystemBuffer;
            ULONG hits = 0;
            if (pct > 100) pct = 100;
            g_Percent = (LONG)pct;
            g_Code    = BlCode((UCHAR)pct);
            st = BlDo(TRUE, g_Code, &hits);
            FillDiag((PBL_DIAG)Irp->AssociatedIrp.SystemBuffer);
            info = sizeof(BL_DIAG);
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (code == IOCTL_BL_SCAN) {
        if (sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BL_DIAG)) {
            ULONG hits = 0;
            st = BlDo(FALSE, g_Code ? g_Code : 0xFF, &hits);
            FillDiag((PBL_DIAG)Irp->AssociatedIrp.SystemBuffer);
            info = sizeof(BL_DIAG);
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
    } else if (code == IOCTL_BL_GET) {
        if (sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BL_DIAG)) {
            FillDiag((PBL_DIAG)Irp->AssociatedIrp.SystemBuffer);
            info = sizeof(BL_DIAG);
            st = STATUS_SUCCESS;
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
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

    return STATUS_SUCCESS;
}
