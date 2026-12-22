/*
 * PROJECT:     LiberNT host-native tests
 * LICENSE:     GPL-2.0-or-later (https://spdx.org/licenses/GPL-2.0-or-later)
 * PURPOSE:     Bound write-through flushes when other files keep moving
 * COPYRIGHT:   Copyright 2026 LiberNT
 */

#include "drivers/filesystems/ntfs_new/write.c"
#include <hostrt.h>

static VolumeContextBlock Volume;
static StreamContextBlock Stream;
static FileContextBlock File;
static FileRecordHeader Record;
static ULONG Moves, Ranges, Volumes, Media, FailAt, Fallbacks;

BOOLEAN NTAPI KeAreApcsDisabled(VOID) { return TRUE; }
VOID FASTCALL ExfAcquirePushLockExclusive(PEX_PUSH_LOCK Lock) { }
VOID FASTCALL ExfReleasePushLockExclusive(PEX_PUSH_LOCK Lock) { }
BOOLEAN NTAPI FsRtlCheckLockForWriteAccess(PFILE_LOCK Lock, PIRP Irp) { return TRUE; }
NTSTATUS NTAPI FsRtlCheckOplock(POPLOCK Oplock, PIRP Irp, PVOID Context,
                               POPLOCK_WAIT_COMPLETE_ROUTINE Complete, POPLOCK_FS_PREPOST_IRP Post)
{
    return STATUS_SUCCESS;
}

BOOLEAN NtfsVolumeIsReadOnly(PNtfsVolume V) { return FALSE; }
UINT8 NtfsVolumeGetSectorsPerCluster(PNtfsVolume V) { return 8; }
BOOLEAN NtfsClustersCoverCacheBlocksKm(ULONGLONG Bytes) { return TRUE; }
PFileRecordHeader NtfsFileRecordGetHeader(PNtfsFileRecord F) { return &Record; }
ULONG NtfsFileRecordGetNumber(PNtfsFileRecord F) { return 64; }
NTSTATUS NtfsRefreshDirectoryRecord(PVolumeContextBlock V, PFileContextBlock F) { return STATUS_SUCCESS; }

NTSTATUS NtfsFileRecordGetDiskRange(PNtfsFileRecord F, PULONGLONG Offset, PULONG Length)
{
    HOST_CHECK(ExIsResourceAcquiredExclusiveLite(&Volume.MetadataResource));
    *Offset = 4096ULL * (Ranges + 1);
    *Length = 1024;
    return STATUS_SUCCESS;
}

NTSTATUS NtfsDiskFlushRangeKm(PDEVICE_OBJECT Device, ULONGLONG Offset, ULONG Length)
{
    ++Ranges;
    HOST_CHECK(Offset == 4096ULL * Ranges && Length == 1024);
    return STATUS_SUCCESS;
}

NTSTATUS NtfsDiskFlushVolumeKm(PDEVICE_OBJECT Device) { ++Volumes; return STATUS_SUCCESS; }

NTSTATUS NtfsDiskFlushMediaKm(PDEVICE_OBJECT Device)
{
    HOST_CHECK(!ExIsResourceAcquiredSharedLite(&Volume.MetadataResource));
    HOST_CHECK(ExIsResourceAcquiredExclusiveLite(&Stream.PagingIoResource));
    HOST_CHECK(ExIsResourceAcquiredExclusiveLite(&Stream.MainResource));
    if (++Media <= Moves)
    {
        NtfsAcquireMetadata(&Volume);
        ++Volume.MetadataMoveGeneration;
        NtfsReleaseMetadata(&Volume);
    }
    return Media == FailAt ? STATUS_IO_DEVICE_ERROR : STATUS_SUCCESS;
}

NTSTATUS NtfsWriteDiskRangeKm(void *Context, ULONG SectorBytes, ULONGLONG Offset, ULONG Length, PUCHAR Buffer)
{
    HOST_CHECK(!ExIsResourceAcquiredSharedLite(&Volume.MetadataResource));
    return STATUS_SUCCESS;
}

NTSTATUS NtfsWriteReservedRuns(PNtfsVolume V, struct DataRun *Runs, PUCHAR Prefix, ULONG PrefixLength,
                               ULONGLONG Offset, PUCHAR Buffer, ULONG Length, NTFS_WRITE_VOLUME_ROUTINE *Write)
{
    return Write(NULL, Volume.BytesPerSector, Offset, Length, Buffer);
}

NTSTATUS NtfsFileRecordWriteResident(PNtfsFileRecord F, PUCHAR Buffer, ULONG Length, ULONGLONG Offset,
                                     NTFS_TRANSFER_RESIDENT_WRITE *Transfer, void *Context, PBOOLEAN Handled)
{
    NTSTATUS Status = Transfer(Context, NULL, NULL, 0);
    /* Simulate a stale resident attribute when WriteResident revalidates a successful transfer. */
    if (NT_SUCCESS(Status))
        Status = STATUS_RETRY;
    *Handled = Status != STATUS_RETRY && Status != STATUS_BUFFER_TOO_SMALL;
    return *Handled ? Status : STATUS_SUCCESS;
}

NTSTATUS NtfsFileRecordWriteFileData(PNtfsFileRecord F, AttributeType Type, PWSTR Name,
                                     PUCHAR Buffer, PULONG Length, PLARGE_INTEGER Offset)
{
    ++Fallbacks;
    return STATUS_UNSUCCESSFUL;
}

static void CheckPromotion(ULONG MoveCount, NTSTATUS Expected)
{
    static DEVICE_OBJECT Device;
    static FILE_OBJECT Object;
    static UCHAR Data[2 * PAGE_SIZE];
    ULONG Completed = HostCompletedIrps;
    PIRP Irp = IoAllocateIrp(1, FALSE);
    PIO_STACK_LOCATION Stack;

    HOST_CHECK(Irp != NULL);
    if (!Irp)
        return;
    Device.DeviceExtension = &Volume;
    Object.FsContext = &Stream;
    Object.FsContext2 = &File;
    Object.Flags = FO_WRITE_THROUGH;
    IoSetNextIrpStackLocation(Irp);
    Stack = IoGetCurrentIrpStackLocation(Irp);
    Stack->MajorFunction = IRP_MJ_WRITE;
    Stack->FileObject = &Object;
    Stack->Parameters.Write.Length = sizeof(Data);
    Irp->AssociatedIrp.SystemBuffer = Data;
    Irp->IoStatus.Information = sizeof(Data);
    Moves = MoveCount;
    Volumes = Media = FailAt = Fallbacks = 0;
    HOST_CHECK(NtfsFsdWrite(&Device, Irp) == Expected);
    HOST_CHECK(Irp->IoStatus.Status == Expected && !Irp->IoStatus.Information);
    HOST_CHECK(HostCompletedIrps == Completed + 1 && !Volume.FileWrites.Count);
    HOST_CHECK(!ExIsResourceAcquiredSharedLite(&Volume.MetadataResource));
    HOST_CHECK(!ExIsResourceAcquiredSharedLite(&Stream.MainResource));
    HOST_CHECK(!ExIsResourceAcquiredSharedLite(&Stream.PagingIoResource));
    IoFreeIrp(Irp);
}

int main(void)
{
    ExInitializeResourceLite(&Volume.MetadataResource);
    ExInitializeResourceLite(&Stream.MainResource);
    ExInitializeResourceLite(&Stream.PagingIoResource);
    Volume.BytesPerSector = 512;
    Volume.DiskVolume = (PNtfsVolume)&Volume;
    File.FileRec = (PNtfsFileRecord)&Record;
    File.StreamCB = &Stream;
    File.RequestedType = TypeData;
    File.DesiredAccess = FILE_WRITE_DATA;

    ExAcquireResourceExclusiveLite(&Stream.MainResource, TRUE);
    ExAcquireResourceExclusiveLite(&Stream.PagingIoResource, TRUE);
    NtfsAcquireMetadata(&Volume);
    Moves = 2;
    HOST_CHECK(NtfsFlushWriteThroughRecord(&Volume, &File, FALSE) == STATUS_SUCCESS);
    HOST_CHECK(Ranges == 3 && Media == 3);
    Moves = 3;
    Ranges = Media = 0;
    HOST_CHECK(NtfsFlushWriteThroughRecord(&Volume, &File, FALSE) == STATUS_RETRY);
    HOST_CHECK(Ranges == 3 && Media == 3);
    Ranges = Media = 0;
    FailAt = 3;
    HOST_CHECK(NtfsFlushWriteThroughRecord(&Volume, &File, FALSE) == STATUS_IO_DEVICE_ERROR);
    HOST_CHECK(Ranges == 3 && Media == 3);
    NtfsReleaseMetadata(&Volume);
    ExReleaseResourceLite(&Stream.PagingIoResource);
    ExReleaseResourceLite(&Stream.MainResource);

    CheckPromotion(3, STATUS_RETRY);
    HOST_CHECK(Volumes == 3 && Media == 3 && !Fallbacks);
    CheckPromotion(0, STATUS_UNSUCCESSFUL);
    HOST_CHECK(Volumes == 1 && Media == 1 && Fallbacks == 1);
    return HOST_CHECK_DONE();
}
