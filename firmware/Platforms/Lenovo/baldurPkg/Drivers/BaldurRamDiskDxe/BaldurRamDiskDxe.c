/** @file
  BaldurRamDiskDxe: publish the Phase-1 FAT16 menu image embedded in the
  firmware volume as a read-only EFI_BLOCK_IO_PROTOCOL device so FatDxe mounts
  \\EFI\\UniXNU\\unixnu.toml without requiring UFS or ABL initrd.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

#define BALDUR_RAMDISK_BLOCK_SIZE  512

STATIC CONST EFI_GUID  gBaldurPhase1PayloadGuid = {
  0x6A6B6F43, 0x2AE5, 0x4A7E, { 0x9C, 0x4E, 0x7C, 0x9A, 0x91, 0x36, 0xD2, 0xB0 }
};

STATIC UINT8                  *mPayload     = NULL;
STATIC UINTN                   mPayloadSize = 0;
STATIC EFI_BLOCK_IO_MEDIA      mMedia;
STATIC EFI_BLOCK_IO_PROTOCOL   mBlockIo;

STATIC
EFI_STATUS
EFIAPI
BaldurBlockReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
BaldurBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  UINT64  Offset;
  UINT64  EndOffset;

  if ((Buffer == NULL) || (BufferSize == 0)) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != This->Media->MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((BufferSize % BALDUR_RAMDISK_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if (Lba > This->Media->LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  Offset    = (UINT64)Lba * BALDUR_RAMDISK_BLOCK_SIZE;
  EndOffset = Offset + BufferSize;
  if ((Offset >= (UINT64)mPayloadSize) || (EndOffset < Offset) || (EndOffset > (UINT64)mPayloadSize)) {
    return EFI_INVALID_PARAMETER;
  }

  CopyMem (Buffer, mPayload + (UINTN)Offset, BufferSize);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
BaldurBlockWrite (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  return EFI_WRITE_PROTECTED;
}

STATIC
EFI_STATUS
EFIAPI
BaldurBlockFlush (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
BaldurRamDiskDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                  Status;
  EFI_HANDLE                  Handle;
  MEDIA_RAM_DISK_DEVICE_PATH  *RamDiskPath;
  EFI_DEVICE_PATH_PROTOCOL    *EndPath;
  UINTN                       DevicePathSize;

  Status = GetSectionFromAnyFv (
             &gBaldurPhase1PayloadGuid,
             EFI_SECTION_RAW,
             0,
             (VOID **)&mPayload,
             &mPayloadSize
             );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BALDUR-RAMDISK: embedded Phase-1 FAT missing: %r\n", Status));
    return EFI_SUCCESS;
  }

  if ((mPayloadSize == 0) || ((mPayloadSize % BALDUR_RAMDISK_BLOCK_SIZE) != 0)) {
    DEBUG ((DEBUG_ERROR, "BALDUR-RAMDISK: invalid FAT size 0x%lx\n", (UINT64)mPayloadSize));
    FreePool (mPayload);
    mPayload = NULL;
    return EFI_LOAD_ERROR;
  }

  ZeroMem (&mMedia, sizeof (mMedia));
  mMedia.MediaId          = 0x42414C44; /* "BALD" */
  mMedia.RemovableMedia   = TRUE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.BlockSize        = BALDUR_RAMDISK_BLOCK_SIZE;
  mMedia.LastBlock        = (mPayloadSize / BALDUR_RAMDISK_BLOCK_SIZE) - 1;
  mMedia.IoAlign          = 0;

  ZeroMem (&mBlockIo, sizeof (mBlockIo));
  mBlockIo.Revision    = EFI_BLOCK_IO_PROTOCOL_REVISION;
  mBlockIo.Media       = &mMedia;
  mBlockIo.Reset       = BaldurBlockReset;
  mBlockIo.ReadBlocks  = BaldurBlockRead;
  mBlockIo.WriteBlocks = BaldurBlockWrite;
  mBlockIo.FlushBlocks = BaldurBlockFlush;

  DevicePathSize = sizeof (MEDIA_RAM_DISK_DEVICE_PATH) + sizeof (EFI_DEVICE_PATH_PROTOCOL);
  RamDiskPath    = AllocateZeroPool (DevicePathSize);
  if (RamDiskPath == NULL) {
    FreePool (mPayload);
    mPayload = NULL;
    return EFI_OUT_OF_RESOURCES;
  }

  RamDiskPath->Header.Type     = MEDIA_DEVICE_PATH;
  RamDiskPath->Header.SubType  = MEDIA_RAM_DISK_DP;
  SetDevicePathNodeLength (RamDiskPath, sizeof (*RamDiskPath));
  RamDiskPath->StartingAddr[0] = (UINT32)(UINTN)mPayload;
  RamDiskPath->StartingAddr[1] = (UINT32)(((UINT64)(UINTN)mPayload) >> 32);
  RamDiskPath->EndingAddr[0]   = (UINT32)((UINT64)(UINTN)mPayload + mPayloadSize - 1);
  RamDiskPath->EndingAddr[1]   = (UINT32)(((UINT64)(UINTN)mPayload + mPayloadSize - 1) >> 32);
  CopyMem (&RamDiskPath->TypeGuid, &gBaldurPhase1PayloadGuid, sizeof (EFI_GUID));

  EndPath = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)RamDiskPath + sizeof (MEDIA_RAM_DISK_DEVICE_PATH));
  SetDevicePathEndNode (EndPath);

  Handle = NULL;
  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiBlockIoProtocolGuid,
                  &mBlockIo,
                  &gEfiDevicePathProtocolGuid,
                  RamDiskPath,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BALDUR-RAMDISK: InstallMultipleProtocolInterfaces failed: %r\n", Status));
    FreePool (RamDiskPath);
    FreePool (mPayload);
    mPayload = NULL;
    return Status;
  }

  DEBUG ((DEBUG_INFO, "BALDUR-RAMDISK: published 0x%lx bytes (%lu blocks)\n", (UINT64)mPayloadSize, (UINT64)mMedia.LastBlock + 1));
  return EFI_SUCCESS;
}
