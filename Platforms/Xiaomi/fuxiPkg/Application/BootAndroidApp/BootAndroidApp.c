/** @file
  BootAndroidApp — hand control back to Android from the UEFI menu.

  Ported from Hercules-Zhaoziyi/mi8-dualboot-lab
  source/edk2-integration/Reboot2PayloadApp.c.

  Difference from Mi8: Mi8 writes a magic value (0x5241 x128) to
  0x17FE00000 and relies on a custom BootShim that tests it. fuxi has no
  such shim and no such reserved window, but it does have a stock ABL that
  reads the AOSP bootloader control block (BCB) out of the "misc" GPT
  partition. So instead of a magic value we set the BCB command to
  "bootonce-boot_a" and warm-reset: the ABL then loads boot_a (Android)
  once, and a normal reboot afterwards returns to the default slot.

  Only the 32-byte command field is rewritten; status/recovery/stage are
  preserved, and the original block is read first so a partition that is
  smaller than one logical block cannot be corrupted.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiApplicationEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/PartitionInfo.h>

//
// AOSP bootloader_message: the command field is the first 32 bytes of the
// BCB. The rest of the structure (status, recovery, stage, reserved) is
// carried through untouched.
//
#define BCB_COMMAND_SIZE  32

//
// One logical block is enough to cover the whole command field on every
// fuxi partition layout we have seen (misc uses 4096-byte logical blocks).
//
#define BCB_READ_SIZE     4096

STATIC
EFI_HANDLE
FindPartitionByName (
  IN CONST CHAR16  *Name
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   *Handles;
  UINTN                        Count;
  UINTN                        Index;
  EFI_PARTITION_INFO_PROTOCOL  *Info;
  EFI_HANDLE                   Found;
  CHAR16                       Entry[37];

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gEfiPartitionInfoProtocolGuid,
                  NULL,
                  &Count,
                  &Handles
                  );
  if (EFI_ERROR (Status)) {
    return NULL;
  }

  Found = NULL;
  for (Index = 0; Index < Count && Found == NULL; Index++) {
    Status = gBS->HandleProtocol (
                    Handles[Index],
                    &gEfiPartitionInfoProtocolGuid,
                    (VOID **)&Info
                    );
    if (EFI_ERROR (Status) || (Info->Type != PARTITION_TYPE_GPT)) {
      continue;
    }

    //
    // The GPT name field is not NUL-terminated when all 36 characters are
    // used, so copy it out and terminate locally.
    //
    CopyMem (Entry, Info->Info.Gpt.PartitionName, sizeof (Info->Info.Gpt.PartitionName));
    Entry[36] = L'\0';
    if (StrCmp (Entry, Name) == 0) {
      Found = Handles[Index];
    }
  }

  FreePool (Handles);
  return Found;
}

STATIC
EFI_STATUS
WriteBootControlCommand (
  IN CONST CHAR8  *Command
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             Partition;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  UINT8                  *Buffer;
  UINTN                  BufferSize;
  UINTN                  CommandLen;

  Partition = FindPartitionByName (L"misc");
  if (Partition == NULL) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: no GPT partition named 'misc'\n"));
    return EFI_NOT_FOUND;
  }

  Status = gBS->HandleProtocol (Partition, &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: misc has no BlockIo: %r\n", Status));
    return Status;
  }

  if (BlockIo->Media->ReadOnly) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: misc is read-only\n"));
    return EFI_WRITE_PROTECTED;
  }

  if (BlockIo->Media->BlockSize == 0) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: misc reports block size 0\n"));
    return EFI_DEVICE_ERROR;
  }

  BufferSize = BCB_READ_SIZE;
  if (BufferSize < BlockIo->Media->BlockSize) {
    BufferSize = BlockIo->Media->BlockSize;
  }

  if (BufferSize > (BlockIo->Media->LastBlock + 1) * BlockIo->Media->BlockSize) {
    BufferSize = (UINTN)((BlockIo->Media->LastBlock + 1) * BlockIo->Media->BlockSize);
  }

  Buffer = AllocateZeroPool (BufferSize);
  if (Buffer == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  //
  // Read the existing block first: only the command field is replaced, so
  // status/recovery/stage survive and a retry after a failed write sees the
  // same baseline.
  //
  Status = BlockIo->ReadBlocks (BlockIo, BlockIo->Media->MediaId, 0, BufferSize, Buffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: reading misc failed: %r\n", Status));
    FreePool (Buffer);
    return Status;
  }

  CommandLen = AsciiStrLen (Command);
  if (CommandLen >= BCB_COMMAND_SIZE) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: command '%a' does not fit in %u bytes\n", Command, BCB_COMMAND_SIZE));
    FreePool (Buffer);
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (Buffer, BCB_COMMAND_SIZE);
  CopyMem (Buffer, Command, CommandLen);

  Status = BlockIo->WriteBlocks (BlockIo, BlockIo->Media->MediaId, 0, BufferSize, Buffer);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "BootAndroid: writing misc failed: %r\n", Status));
    FreePool (Buffer);
    return Status;
  }

  Status = BlockIo->FlushBlocks (BlockIo);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_WARN, "BootAndroid: flush failed (continuing): %r\n", Status));
  }

  FreePool (Buffer);
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
BootAndroidAppEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  DEBUG ((DEBUG_INFO, "BootAndroid: requesting boot_a through the misc BCB\n"));

  Status = WriteBootControlCommand ("bootonce-boot_a");
  if (EFI_ERROR (Status)) {
    //
    // Do not reset: leaving the menu up lets the user pick iOS instead of
    // dropping into a slot selection we did not ask for.
    //
    DEBUG ((DEBUG_ERROR, "BootAndroid: cannot set BCB, staying in firmware: %r\n", Status));
    gBS->Stall (3 * 1000 * 1000);
    return Status;
  }

  DEBUG ((DEBUG_INFO, "BootAndroid: BCB set to bootonce-boot_a, warm reset\n"));
  gRT->ResetSystem (EfiResetWarm, EFI_SUCCESS, 0, NULL);

  //
  // ResetSystem does not return on success.
  //
  CpuDeadLoop ();
  return EFI_SUCCESS;
}
