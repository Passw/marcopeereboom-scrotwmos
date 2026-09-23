/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Minimal freestanding UEFI definitions -- only what swmstub uses, grown
 * as the stub grows.  We carry our own instead of gnu-efi/EDK2: the stub
 * is built with the tree's own gcc (freestanding, -fPIC) and linked
 * straight to a PE32+ EFI application by ld's i386pep emulation, so no
 * third-party EFI framework is a dependency.  Layout and calling
 * convention follow the UEFI spec; field offsets in the system table are
 * load-bearing (the firmware fills them), so members up to the ones we
 * use are laid out exactly, and the tail is elided.
 */
#ifndef SWMSTUB_EFI_H
#define SWMSTUB_EFI_H

#include <stddef.h>	/* size_t, from the freestanding header set */

typedef unsigned char		UINT8;
typedef unsigned short		UINT16;
typedef unsigned int		UINT32;
typedef unsigned long long	UINT64;
typedef unsigned long		UINTN;	/* natural width: 64-bit on x86_64 */
typedef long			INTN;
typedef unsigned short		CHAR16;	/* UEFI strings are UTF-16 */
typedef void			VOID;

typedef UINTN			EFI_STATUS;
typedef VOID		       *EFI_HANDLE;

/* The firmware calls us, and we call it, in the MS x64 ABI. */
#define EFIAPI __attribute__((ms_abi))

/* Status codes: the high bit marks an error (UEFI spec appendix D). */
#define EFI_ERROR_BIT		((UINTN)1 << (sizeof(UINTN) * 8 - 1))
#define EFI_SUCCESS		0
#define EFI_LOAD_ERROR		(EFI_ERROR_BIT | 1)
#define EFI_INVALID_PARAMETER	(EFI_ERROR_BIT | 2)
#define EFI_UNSUPPORTED		(EFI_ERROR_BIT | 3)
#define EFI_BUFFER_TOO_SMALL	(EFI_ERROR_BIT | 5)
#define EFI_NOT_READY		(EFI_ERROR_BIT | 6)
#define EFI_NOT_FOUND		(EFI_ERROR_BIT | 14)

typedef struct {
	UINT32	Data1;
	UINT16	Data2;
	UINT16	Data3;
	UINT8	Data4[8];
} EFI_GUID;

/*
 * SIMPLE_TEXT_OUTPUT: text, color, clear and the cursor.  TestString,
 * QueryMode, SetMode and SetCursorPosition are placeholders that keep the
 * used members at their spec offsets.  Visible is a UEFI BOOLEAN (UINT8).
 */
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, UINT8);
	EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *,
	    CHAR16 *);
	VOID	   *TestString;
	VOID	   *QueryMode;
	VOID	   *SetMode;
	EFI_STATUS (EFIAPI *SetAttribute)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *,
	    UINTN);
	EFI_STATUS (EFIAPI *ClearScreen)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *);
	VOID	   *SetCursorPosition;
	EFI_STATUS (EFIAPI *EnableCursor)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *,
	    UINT8);
	/* Mode elided */
};

/* SetAttribute: a foreground color OR'd with a background color. */
#define EFI_LIGHTGREEN		0x0a
#define EFI_BACKGROUND_BLACK	0x00

/* SIMPLE_TEXT_INPUT: a keystroke is a scan code (function keys) plus a
 * Unicode character (0 when the key has no character, e.g. an arrow). */
typedef struct {
	UINT16	ScanCode;
	CHAR16	UnicodeChar;
} EFI_INPUT_KEY;

struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
typedef struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_INPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *, UINT8);
	EFI_STATUS (EFIAPI *ReadKeyStroke)(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *,
	    EFI_INPUT_KEY *);
	VOID	   *WaitForKey;		/* EFI_EVENT; unused (we poll) */
};

typedef struct {
	UINT64		Signature;
	UINT32		Revision;
	UINT32		HeaderSize;
	UINT32		CRC32;
	UINT32		Reserved;
} EFI_TABLE_HEADER;

/*
 * Boot services: only the calls the stub uses get a real signature; the
 * rest are VOID * placeholders that exist solely to place the used ones
 * at their spec offsets (the firmware fills the whole table).  The
 * _Static_asserts below are the safety net -- a wrong offset here is a
 * firmware crash, not a warning, so we check the load-bearing ones at
 * compile time.
 */
struct _EFI_BOOT_SERVICES;
typedef struct _EFI_BOOT_SERVICES EFI_BOOT_SERVICES;

typedef EFI_STATUS (EFIAPI *EFI_ALLOCATE_POOL)(int PoolType, UINTN Size,
    VOID **Buffer);
typedef EFI_STATUS (EFIAPI *EFI_FREE_POOL)(VOID *Buffer);
typedef EFI_STATUS (EFIAPI *EFI_HANDLE_PROTOCOL)(EFI_HANDLE Handle,
    EFI_GUID *Protocol, VOID **Interface);

/*
 * LoadImage from a memory buffer (SourceBuffer/SourceSize, DevicePath NULL):
 * the firmware parses the PE we hand it, so the stub needs no device path.
 * StartImage transfers control to it.  BootPolicy is a UEFI BOOLEAN (UINT8).
 */
typedef EFI_STATUS (EFIAPI *EFI_IMAGE_LOAD)(UINT8 BootPolicy,
    EFI_HANDLE ParentImageHandle, VOID *DevicePath, VOID *SourceBuffer,
    UINTN SourceSize, EFI_HANDLE *ImageHandle);
typedef EFI_STATUS (EFIAPI *EFI_IMAGE_START)(EFI_HANDLE ImageHandle,
    UINTN *ExitDataSize, CHAR16 **ExitData);
/* Stall: busy-wait at least Microseconds. */
typedef EFI_STATUS (EFIAPI *EFI_STALL)(UINTN Microseconds);

#define EfiLoaderData	2	/* EFI_MEMORY_TYPE for AllocatePool */

struct _EFI_BOOT_SERVICES {
	EFI_TABLE_HEADER	Hdr;
	VOID		       *RaiseTPL;
	VOID		       *RestoreTPL;
	VOID		       *AllocatePages;
	VOID		       *FreePages;
	VOID		       *GetMemoryMap;
	EFI_ALLOCATE_POOL	AllocatePool;
	EFI_FREE_POOL		FreePool;
	VOID		       *CreateEvent;
	VOID		       *SetTimer;
	VOID		       *WaitForEvent;
	VOID		       *SignalEvent;
	VOID		       *CloseEvent;
	VOID		       *CheckEvent;
	VOID		       *InstallProtocolInterface;
	VOID		       *ReinstallProtocolInterface;
	VOID		       *UninstallProtocolInterface;
	EFI_HANDLE_PROTOCOL	HandleProtocol;
	VOID		       *Reserved;
	VOID		       *RegisterProtocolNotify;
	VOID		       *LocateHandle;
	VOID		       *LocateDevicePath;
	VOID		       *InstallConfigurationTable;
	EFI_IMAGE_LOAD		LoadImage;
	EFI_IMAGE_START		StartImage;
	VOID		       *Exit;
	VOID		       *UnloadImage;
	VOID		       *ExitBootServices;
	VOID		       *GetNextMonotonicCount;
	EFI_STALL		Stall;
	/* remaining members elided; add in spec order as needed */
};

/*
 * Runtime services: same treatment as boot services -- only SetVariable gets
 * a real signature; the eight services before it in the spec are VOID *
 * placeholders that exist solely to land SetVariable at its spec offset (the
 * firmware fills the whole table).  SetVariable is the ninth service, so after
 * the 24-byte table header come GetTime, SetTime, GetWakeupTime,
 * SetWakeupTime, SetVirtualAddressMap, ConvertPointer, GetVariable,
 * GetNextVariableName, then SetVariable -- eight pointers = 64 bytes, so
 * SetVariable sits at offset 88 (the _Static_assert below is the safety net).
 * The stub uses it once, to publish the boot handoff as a VOLATILE EFI
 * variable (see keys.h KEYS_HANDOFF_EFI_*).
 */
struct _EFI_RUNTIME_SERVICES;
typedef struct _EFI_RUNTIME_SERVICES EFI_RUNTIME_SERVICES;

typedef EFI_STATUS (EFIAPI *EFI_SET_VARIABLE)(CHAR16 *VariableName,
    EFI_GUID *VendorGuid, UINT32 Attributes, UINTN DataSize, VOID *Data);

struct _EFI_RUNTIME_SERVICES {
	EFI_TABLE_HEADER	Hdr;
	VOID		       *GetTime;
	VOID		       *SetTime;
	VOID		       *GetWakeupTime;
	VOID		       *SetWakeupTime;
	VOID		       *SetVirtualAddressMap;
	VOID		       *ConvertPointer;
	VOID		       *GetVariable;
	VOID		       *GetNextVariableName;
	EFI_SET_VARIABLE	SetVariable;
	/* remaining members elided; add in spec order as needed */
};

/*
 * System table.  Members are placed exactly per the spec (the firmware
 * writes them at these offsets); the tail past BootServices is not yet
 * used and is omitted -- add fields here in order as the stub needs them.
 */
typedef struct {
	EFI_TABLE_HEADER		Hdr;
	CHAR16			       *FirmwareVendor;
	UINT32				FirmwareRevision;
	EFI_HANDLE			ConsoleInHandle;
	EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;
	EFI_HANDLE			ConsoleOutHandle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
	EFI_HANDLE			StandardErrorHandle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
	EFI_RUNTIME_SERVICES	       *RuntimeServices;
	EFI_BOOT_SERVICES	       *BootServices;
	/* NumberOfTableEntries, ConfigurationTable elided */
} EFI_SYSTEM_TABLE;

/*
 * Loaded-image protocol: the stub asks it for the DeviceHandle it was
 * loaded from, i.e. the ESP, so it can reach that volume's filesystem.
 * Members past DeviceHandle are elided.
 */
typedef struct {
	UINT32		Revision;
	EFI_HANDLE	ParentHandle;
	VOID	       *SystemTable;
	EFI_HANDLE	DeviceHandle;
} EFI_LOADED_IMAGE_PROTOCOL;

/* File protocol: an open file (or a directory).  Delete/Write/positions/
 * info/flush are placeholders to keep Read at its spec offset. */
struct _EFI_FILE_PROTOCOL;
typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct _EFI_FILE_PROTOCOL {
	UINT64		Revision;
	EFI_STATUS (EFIAPI *Open)(EFI_FILE_PROTOCOL *This,
	    EFI_FILE_PROTOCOL **New, CHAR16 *Name, UINT64 Mode, UINT64 Attr);
	EFI_STATUS (EFIAPI *Close)(EFI_FILE_PROTOCOL *This);
	VOID	       *Delete;
	EFI_STATUS (EFIAPI *Read)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize,
	    VOID *Buffer);
	VOID	       *Write;
	VOID	       *GetPosition;
	VOID	       *SetPosition;
	EFI_STATUS (EFIAPI *GetInfo)(EFI_FILE_PROTOCOL *This, EFI_GUID *InfoType,
	    UINTN *BufferSize, VOID *Buffer);
	/* SetInfo, Flush elided */
};

/*
 * EFI_FILE_INFO (from GetInfo with EFI_FILE_INFO_ID): the stub needs only
 * FileSize, to allocate the exact buffer for a file before reading it.  The
 * time fields and the flexible FileName tail are elided past what we read.
 */
typedef struct {
	UINT64	Size;
	UINT64	FileSize;
	/* PhysicalSize, times, Attribute, FileName[] follow; unused */
} EFI_FILE_INFO;

/* Simple-file-system protocol: hands out the volume root. */
struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
	UINT64		Revision;
	EFI_STATUS (EFIAPI *OpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This,
	    EFI_FILE_PROTOCOL **Root);
};

#define EFI_FILE_MODE_READ	0x0000000000000001ULL

/* Load-bearing offsets: a mismatch is a crash, so fail the build instead. */
_Static_assert(offsetof(EFI_SYSTEM_TABLE, ConOut) == 64, "ConOut offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, BootServices) == 96,
    "BootServices offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, AllocatePool) == 64,
    "AllocatePool offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, FreePool) == 72, "FreePool offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, HandleProtocol) == 152,
    "HandleProtocol offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LoadImage) == 200,
    "LoadImage offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, StartImage) == 208,
    "StartImage offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, Stall) == 248, "Stall offset");
_Static_assert(offsetof(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, OutputString) == 8,
    "OutputString offset");
_Static_assert(offsetof(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, SetAttribute) == 40,
    "SetAttribute offset");
_Static_assert(offsetof(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, ClearScreen) == 48,
    "ClearScreen offset");
_Static_assert(offsetof(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL, EnableCursor) == 64,
    "EnableCursor offset");
_Static_assert(offsetof(EFI_SYSTEM_TABLE, RuntimeServices) == 88,
    "RuntimeServices offset");
_Static_assert(offsetof(EFI_RUNTIME_SERVICES, SetVariable) == 88,
    "SetVariable offset");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle) == 24,
    "DeviceHandle offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, Read) == 32, "File Read offset");
_Static_assert(offsetof(EFI_FILE_PROTOCOL, GetInfo) == 64,
    "File GetInfo offset");
_Static_assert(offsetof(EFI_FILE_INFO, FileSize) == 8, "FileSize offset");

/*
 * Freestanding C runtime (rt.c): the libc symbols a -nostdlib image
 * needs.  memset must keep the standard signature -- gcc emits calls to
 * it by name even under -ffreestanding.
 */
void  *memset(void *, int, size_t);
void  *memcpy(void *, const void *, size_t);
void  *memmove(void *, const void *, size_t);
int    memcmp(const void *, const void *, size_t);
size_t strlen(const char *);
void   explicit_bzero(void *, size_t);

/* A firmware-pool heap for libkeys (bcrypt_pbkdf).  rt_init before use. */
void   rt_init(EFI_BOOT_SERVICES *bs);
void  *malloc(size_t);
void  *calloc(size_t, size_t);
void   free(void *);
/* Zero the stack window the crypto ran on (bcrypt leaves key-equivalent
 * residue there); call after the unwrap, before any ExitBootServices. */
void   stack_wipe(void);
/* Present only to satisfy the linker (bcrypt's error path); unreached. */
void   arc4random_buf(void *, size_t);
void   randombytes(unsigned char *, unsigned long long);

/*
 * ESP file access (esp.c): read a whole file (up to max bytes; a larger
 * file is refused) from the volume the stub was loaded from.  On
 * EFI_SUCCESS the caller owns *buf_out and frees it with
 * st->BootServices->FreePool.
 */
#define ESP_KEYS_MAX	(1U << 20)		/* keys.wrap: metadata, 1 MiB */
#define ESP_BLOB_MAX	(512UL << 20)		/* boot image: up to 512 MiB */
EFI_STATUS esp_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const CHAR16 *name, UINTN max,
    void **buf_out, UINTN *len_out);

#endif /* SWMSTUB_EFI_H */
