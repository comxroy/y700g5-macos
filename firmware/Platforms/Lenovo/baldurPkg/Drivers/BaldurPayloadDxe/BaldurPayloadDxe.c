/** @file
  BaldurPayloadDxe: publish the Phase-2 payload embedded behind the UEFI FD in
  boot_a as a read-only EFI_BLOCK_IO_PROTOCOL block device.

  BootShim (built with -DEMBEDDED_PAYLOAD_SIZE) leaves the payload in place at
  x2 = x1 + FD_SIZE and passes x3 = payload size.  BaldurSec saves both in a
  BALDUR_PAYLOAD_INFO HOB (mBaldurPayloadHobGuid).  The payload is either a
  raw FAT32 image or a UNXNFAT1 chunked-LZMA image (same container format as
  UniXNURamDiskDxe).  DiskIoDxe / PartitionDxe / FatDxe then bind to the
  handle and mount \\EFI\\UniXNU\\unixnu.toml automatically.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DevicePathLib.h>
#include <Library/HobLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

//
// Same GUID as baldurPkg/Sec/Sec.c mBaldurPayloadHobGuid.
//
STATIC CONST EFI_GUID  mBaldurPayloadHobGuid = {
  0x5E1D9C3A, 0x7B24, 0x4F0E, { 0x9A, 0x6D, 0x2C, 0x8F, 0x1B, 0x4E, 0x7D, 0x10 }
};

STATIC CONST EFI_GUID  mBaldurPayloadDeviceGuid = {
  0x6A3F1B24, 0x8E57, 0x4C39, { 0x9D, 0x2A, 0xB1, 0x74, 0xE0, 0x5C, 0x33, 0x17 }
};

typedef struct {
  UINT64  Base;
  UINT64  Size;
  UINT64  EntryFdt;
} BALDUR_PAYLOAD_INFO;

#define BALDUR_PAYLOAD_BLOCK_SIZE   512U
#define BALDUR_PACKED_MAGIC         "UNXNFAT1"
#define BALDUR_PACKED_HEADER_SIZE   24U
#define BALDUR_PACKED_CHUNK_SIZE    (1024U * 1024U)
#define BALDUR_PACKED_MAX_LOGICAL   (1024ULL * 1024ULL * 1024ULL)

//
// LZMA UEFI decompression interface from MdeModulePkg/Library/LzmaCustomDecompressLib
// (linked as a NULL library class instance of this module, see baldur.dsc).
// The header is internal to the library, so declare the two entry points here.
//
RETURN_STATUS
EFIAPI
LzmaUefiDecompressGetInfo (
  IN  CONST VOID  *Source,
  IN  UINT32      SourceSize,
  OUT UINT32      *DestinationSize,
  OUT UINT32      *ScratchSize
  );

RETURN_STATUS
EFIAPI
LzmaUefiDecompress (
  IN CONST VOID  *Source,
  IN UINTN       SourceSize,
  IN OUT VOID    *Destination,
  IN OUT VOID    *Scratch
  );

STATIC UINT8                  *mPayload;
STATIC UINTN                   mStoredSize;
STATIC UINT64                  mEntryFdt;
STATIC BOOLEAN                 mPacked;
STATIC UINT64                  mLogicalSize;
STATIC UINT32                  mChunkCount;
STATIC UINT8                  *mChunkCache;
STATIC VOID                   *mScratch;
STATIC UINT32                  mScratchSize;
STATIC UINT32                  mCachedChunk = MAX_UINT32;
STATIC EFI_BLOCK_IO_MEDIA      mMedia;
STATIC EFI_BLOCK_IO_PROTOCOL   mBlockIo;

/**
  Decode one UNXNFAT1 chunk into mChunkCache.

  @param[in]  Index  Zero based chunk index.

  @retval EFI_SUCCESS            The chunk is now in mChunkCache.
  @retval EFI_COMPROMISED_DATA   The chunk headers or LZMA payload are invalid.
  @retval EFI_OUT_OF_RESOURCES   Scratch buffer allocation failed.
**/
STATIC
EFI_STATUS
BaldurReadPackedChunk (
  IN UINT32  Index
  )
{
  UINT32         Offset;
  UINT32         Length;
  UINT32         DestinationSize;
  UINT32         ScratchSize;
  UINT64         Expected;
  RETURN_STATUS  Result;

  if (Index == mCachedChunk) {
    return EFI_SUCCESS;
  }

  if (Index >= mChunkCount) {
    return EFI_INVALID_PARAMETER;
  }

  Offset = ReadUnaligned32 ((CONST UINT32 *)(mPayload + BALDUR_PACKED_HEADER_SIZE + (UINTN)Index * 8));
  Length = ReadUnaligned32 ((CONST UINT32 *)(mPayload + BALDUR_PACKED_HEADER_SIZE + (UINTN)Index * 8 + 4));

  if ((Offset < BALDUR_PACKED_HEADER_SIZE + mChunkCount * 8) ||
      (Length < 16) ||
      ((UINT64)Offset + Length > (UINT64)mStoredSize))
  {
    return EFI_COMPROMISED_DATA;
  }

  Result = LzmaUefiDecompressGetInfo (mPayload + Offset, Length, &DestinationSize, &ScratchSize);
  Expected = MIN ((UINT64)BALDUR_PACKED_CHUNK_SIZE, mLogicalSize - (UINT64)Index * BALDUR_PACKED_CHUNK_SIZE);
  if (RETURN_ERROR (Result) || (DestinationSize != (UINT32)Expected)) {
    return EFI_COMPROMISED_DATA;
  }

  if (ScratchSize > mScratchSize) {
    if (mScratch != NULL) {
      FreePool (mScratch);
      mScratch     = NULL;
      mScratchSize = 0;
    }

    mScratch = AllocatePool (ScratchSize);
    if (mScratch == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }

    mScratchSize = ScratchSize;
  }

  Result = LzmaUefiDecompress (mPayload + Offset, Length, mChunkCache, mScratch);
  if (RETURN_ERROR (Result)) {
    return EFI_COMPROMISED_DATA;
  }

  mCachedChunk = Index;
  return EFI_SUCCESS;
}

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
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  if (MediaId != mMedia.MediaId) {
    return EFI_MEDIA_CHANGED;
  }

  if ((BufferSize % BALDUR_PAYLOAD_BLOCK_SIZE) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  if ((Lba > mMedia.LastBlock) ||
      ((BufferSize / BALDUR_PAYLOAD_BLOCK_SIZE) > (mMedia.LastBlock + 1 - Lba)))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (mPacked) {
    UINT64      Position = (UINT64)Lba * BALDUR_PAYLOAD_BLOCK_SIZE;
    UINTN       Copied   = 0;
    EFI_STATUS  Status;

    while (Copied < BufferSize) {
      UINT32  Index   = (UINT32)(Position / BALDUR_PACKED_CHUNK_SIZE);
      UINTN   InChunk = (UINTN)(Position % BALDUR_PACKED_CHUNK_SIZE);
      UINTN   Bytes   = MIN (BufferSize - Copied, (UINTN)BALDUR_PACKED_CHUNK_SIZE - InChunk);

      Status = BaldurReadPackedChunk (Index);
      if (EFI_ERROR (Status)) {
        return Status;
      }

      CopyMem ((UINT8 *)Buffer + Copied, mChunkCache + InChunk, Bytes);
      Copied   += Bytes;
      Position += Bytes;
    }
  } else {
    CopyMem (Buffer, mPayload + (UINTN)Lba * BALDUR_PAYLOAD_BLOCK_SIZE, BufferSize);
  }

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

/**
  Validate a UNXNFAT1 header and prepare the chunk cache.

  @param[in]  StoredSize  Number of stored (compressed) bytes.

  @retval EFI_SUCCESS            Packed volume accepted and chunk 0 decoded.
  @retval EFI_VOLUME_CORRUPTED   Invalid geometry.
  @retval EFI_OUT_OF_RESOURCES   Chunk cache allocation failed.
**/
STATIC
EFI_STATUS
BaldurOpenPackedPayload (
  IN UINTN  StoredSize
  )
{
  UINT32      ChunkSize;
  UINT64      LogicalSize;
  UINT32      ChunkCount;
  UINT64      TableEnd;
  EFI_STATUS  Status;

  LogicalSize = ReadUnaligned64 ((CONST UINT64 *)(mPayload + 8));
  ChunkSize   = ReadUnaligned32 ((CONST UINT32 *)(mPayload + 16));
  ChunkCount  = ReadUnaligned32 ((CONST UINT32 *)(mPayload + 20));
  TableEnd    = (UINT64)BALDUR_PACKED_HEADER_SIZE + (UINT64)ChunkCount * 8;

  if ((ChunkSize != BALDUR_PACKED_CHUNK_SIZE) ||
      (LogicalSize == 0) ||
      (LogicalSize > BALDUR_PACKED_MAX_LOGICAL) ||
      ((LogicalSize % BALDUR_PAYLOAD_BLOCK_SIZE) != 0) ||
      (ChunkCount != (UINT32)((LogicalSize + BALDUR_PACKED_CHUNK_SIZE - 1) / BALDUR_PACKED_CHUNK_SIZE)) ||
      (TableEnd > (UINT64)StoredSize))
  {
    return EFI_VOLUME_CORRUPTED;
  }

  mLogicalSize = LogicalSize;
  mChunkCount  = ChunkCount;

  mChunkCache = AllocatePool (BALDUR_PACKED_CHUNK_SIZE);
  if (mChunkCache == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  mCachedChunk = MAX_UINT32;
  Status       = BaldurReadPackedChunk (0);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
BaldurPayloadDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                  Status;
  EFI_HANDLE                  Handle;
  EFI_HOB_GUID_TYPE           *Hob;
  BALDUR_PAYLOAD_INFO         *Info;
  CONST UINT8                 *BootSector;
  MEDIA_RAM_DISK_DEVICE_PATH  *RamDiskPath;
  EFI_DEVICE_PATH_PROTOCOL    *EndPath;
  UINTN                       DevicePathSize;

  mPayload     = NULL;
  mStoredSize  = 0;
  mEntryFdt    = 0;
  mPacked      = FALSE;
  mLogicalSize = 0;
  mChunkCount  = 0;
  mChunkCache  = NULL;
  mScratch     = NULL;
  mScratchSize = 0;
  mCachedChunk = MAX_UINT32;

  Hob = GetFirstGuidHob (&mBaldurPayloadHobGuid);
  if ((Hob == NULL) || (GET_GUID_HOB_DATA_SIZE (Hob) < sizeof (BALDUR_PAYLOAD_INFO))) {
    DEBUG ((DEBUG_ERROR, "BALDUR-PAYLOAD: entry argument HOB is missing\n"));
    return EFI_NOT_FOUND;
  }

  Info        = (BALDUR_PAYLOAD_INFO *)GET_GUID_HOB_DATA (Hob);
  mEntryFdt   = Info->EntryFdt;
  mPayload    = (UINT8 *)(UINTN)Info->Base;
  mStoredSize = (UINTN)Info->Size;

  DEBUG ((DEBUG_INFO, "BALDUR-PAYLOAD: HOB base=0x%lx size=0x%lx fdt=0x%lx\n",
          Info->Base, Info->Size, Info->EntryFdt));

  if ((mPayload == NULL) || (mStoredSize == 0) ||
      ((mStoredSize % BALDUR_PAYLOAD_BLOCK_SIZE) != 0))
  {
    DEBUG ((DEBUG_ERROR, "BALDUR-PAYLOAD: invalid payload 0x%lx size 0x%lx\n", Info->Base, Info->Size));
    return EFI_LOAD_ERROR;
  }

  if (CompareMem (mPayload, BALDUR_PACKED_MAGIC, 8) == 0) {
    mPacked = TRUE;
    Status  = BaldurOpenPackedPayload (mStoredSize);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "BALDUR-PAYLOAD: UNXNFAT1 payload invalid: %r\n", Status));
      goto Failed;
    }

    BootSector = mChunkCache;
  } else {
    mLogicalSize = mStoredSize;
    BootSector   = mPayload;
  }

  if ((BootSector[BALDUR_PAYLOAD_BLOCK_SIZE - 2] != 0x55) ||
      (BootSector[BALDUR_PAYLOAD_BLOCK_SIZE - 1] != 0xAA))
  {
    DEBUG ((DEBUG_ERROR, "BALDUR-PAYLOAD: no FAT boot signature at 0x%lx\n", Info->Base));
    Status = EFI_LOAD_ERROR;
    goto Failed;
  }

  DEBUG ((DEBUG_INFO, "BALDUR-PAYLOAD: logical volume 0x%lx bytes (%lu blocks) packed=%d\n",
          mLogicalSize, (UINT64)(mLogicalSize / BALDUR_PAYLOAD_BLOCK_SIZE), mPacked));

  ZeroMem (&mMedia, sizeof (mMedia));
  mMedia.MediaId          = 0x424C4450; /* "BLDP" */
  mMedia.RemovableMedia   = TRUE;
  mMedia.MediaPresent     = TRUE;
  mMedia.LogicalPartition = FALSE;
  mMedia.ReadOnly         = TRUE;
  mMedia.WriteCaching     = FALSE;
  mMedia.BlockSize        = BALDUR_PAYLOAD_BLOCK_SIZE;
  mMedia.IoAlign          = 0;
  mMedia.LastBlock        = (EFI_LBA)(mLogicalSize / BALDUR_PAYLOAD_BLOCK_SIZE) - 1;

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
    Status = EFI_OUT_OF_RESOURCES;
    goto Failed;
  }

  RamDiskPath->Header.Type     = MEDIA_DEVICE_PATH;
  RamDiskPath->Header.SubType  = MEDIA_RAM_DISK_DP;
  SetDevicePathNodeLength (RamDiskPath, sizeof (*RamDiskPath));
  RamDiskPath->StartingAddr[0] = (UINT32)(UINTN)mPayload;
  RamDiskPath->StartingAddr[1] = (UINT32)(((UINT64)(UINTN)mPayload) >> 32);
  RamDiskPath->EndingAddr[0]   = (UINT32)((UINT64)(UINTN)mPayload + mStoredSize - 1);
  RamDiskPath->EndingAddr[1]   = (UINT32)(((UINT64)(UINTN)mPayload + mStoredSize - 1) >> 32);
  CopyMem (&RamDiskPath->TypeGuid, &mBaldurPayloadDeviceGuid, sizeof (EFI_GUID));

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
    DEBUG ((DEBUG_ERROR, "BALDUR-PAYLOAD: BlockIo install failed: %r\n", Status));
    FreePool (RamDiskPath);
    goto Failed;
  }

  DEBUG ((DEBUG_INFO, "BALDUR-PAYLOAD: published block device at 0x%lx (stored 0x%lx)\n",
          (UINT64)(UINTN)mPayload, (UINT64)mStoredSize));
  return EFI_SUCCESS;

Failed:
  if (mChunkCache != NULL) {
    FreePool (mChunkCache);
    mChunkCache = NULL;
  }

  if (mScratch != NULL) {
    FreePool (mScratch);
    mScratch = NULL;
  }

  return Status;
}
