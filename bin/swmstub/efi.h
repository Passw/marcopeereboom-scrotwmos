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
typedef short			INT16;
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
#define EFI_ALREADY_STARTED	(EFI_ERROR_BIT | 20)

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
#define EFI_BROWN		0x06	/* amber, on the firmware's palette */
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
 * Device paths (UEFI spec 10.2): a chain of nodes, each a 4-byte header
 * (type, subtype, little-endian length) and its data, ended by an END
 * node.  The nodes are byte-packed; Length counts the header.
 */
typedef struct {
	UINT8	Type;
	UINT8	SubType;
	UINT8	Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

#define MEDIA_DEVICE_PATH		0x04
#define MEDIA_HARDDRIVE_DP		0x01
#define MEDIA_VENDOR_DP			0x03
#define END_DEVICE_PATH_TYPE		0x7f
#define END_ENTIRE_DEVICE_PATH_SUBTYPE	0xff

/*
 * A hard-drive media node (UEFI spec 10.3.5.1): the partition the path
 * goes through.  For a GPT disk (SignatureType 2) Signature is the
 * partition's unique GUID, its bytes as the GPT entry holds them.
 */
#define HARDDRIVE_SIGNATURE_GUID	0x02
typedef struct {
	EFI_DEVICE_PATH_PROTOCOL	Header;
	UINT32				PartitionNumber;
	UINT64				PartitionStart;
	UINT64				PartitionSize;
	UINT8				Signature[16];
	UINT8				MBRType;
	UINT8				SignatureType;
} __attribute__((packed)) HARDDRIVE_DEVICE_PATH;

/* A vendor media node: the header, then the vendor GUID (unaligned). */
typedef struct {
	EFI_DEVICE_PATH_PROTOCOL	Header;
	EFI_GUID			Guid;
} __attribute__((packed)) VENDOR_DEVICE_PATH;

/*
 * The Linux initrd device path: one vendor media node carrying
 * LINUX_EFI_INITRD_MEDIA_GUID, then END.  The kernel's EFI stub looks it
 * up with LocateDevicePath and loads the initrd through the LoadFile2
 * protocol on the same handle (drivers/firmware/efi/libstub/
 * efi-stub-helper.c, efi_load_initrd_dev_path).
 */
typedef struct {
	VENDOR_DEVICE_PATH		Vendor;
	EFI_DEVICE_PATH_PROTOCOL	End;
} __attribute__((packed)) EFI_INITRD_DEVICE_PATH;

/* The one such path, as the kernel's EFI stub spells it. */
#define EFI_INITRD_DEVICE_PATH_INIT \
	{ { { MEDIA_DEVICE_PATH, MEDIA_VENDOR_DP, \
	    { sizeof(VENDOR_DEVICE_PATH), 0 } }, \
	    LINUX_EFI_INITRD_MEDIA_GUID }, \
	{ END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, \
	    { sizeof(EFI_DEVICE_PATH_PROTOCOL), 0 } } }

#define EFI_DEVICE_PATH_PROTOCOL_GUID \
	{ 0x09576e91, 0x6d3f, 0x11d2, \
	    { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define EFI_LOAD_FILE2_PROTOCOL_GUID \
	{ 0x4006c0c1, 0xfcb3, 0x403e, \
	    { 0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d } }
#define LINUX_EFI_INITRD_MEDIA_GUID \
	{ 0x5568e427, 0x68fc, 0x4f3d, \
	    { 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68 } }

/*
 * LoadFile2 (UEFI spec 13.2): load the file behind FilePath into Buffer.
 * A NULL Buffer, or a *BufferSize too small, is answered with
 * EFI_BUFFER_TOO_SMALL and the needed size in *BufferSize.  BootPolicy is
 * a UEFI BOOLEAN and must be FALSE for LoadFile2.
 */
struct _EFI_LOAD_FILE2_PROTOCOL;
typedef struct _EFI_LOAD_FILE2_PROTOCOL EFI_LOAD_FILE2_PROTOCOL;
struct _EFI_LOAD_FILE2_PROTOCOL {
	EFI_STATUS (EFIAPI *LoadFile)(EFI_LOAD_FILE2_PROTOCOL *This,
	    EFI_DEVICE_PATH_PROTOCOL *FilePath, UINT8 BootPolicy,
	    UINTN *BufferSize, VOID *Buffer);
};

/*
 * InstallMultipleProtocolInterfaces (UEFI spec 7.3): attach each (GUID,
 * interface) pair of the NULL-ended list to *Handle (a NULL *Handle makes a
 * new handle), all or none.  It refuses with EFI_ALREADY_STARTED when a
 * device path in the list is already on some handle, so a second provider
 * of one device path cannot be installed.  InstallProtocolInterface lacks
 * that check.  LocateDevicePath: the handle whose device path best matches
 * *DevicePath and that carries Protocol; *DevicePath is left at the
 * unmatched rest.
 */
typedef EFI_STATUS (EFIAPI *EFI_INSTALL_MULTIPLE_PROTOCOL_INTERFACES)(
    EFI_HANDLE *Handle, ...);
typedef EFI_STATUS (EFIAPI *EFI_LOCATE_DEVICE_PATH)(EFI_GUID *Protocol,
    EFI_DEVICE_PATH_PROTOCOL **DevicePath, EFI_HANDLE *Device);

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
typedef EFI_STATUS (EFIAPI *EFI_SET_WATCHDOG_TIMER)(UINTN Timeout,
    UINT64 WatchdogCode, UINTN DataSize, CHAR16 *WatchdogData);

#define EfiLoaderData	2	/* EFI_MEMORY_TYPE for AllocatePool */

/* LocateProtocol: the first instance of a protocol, by its GUID. */
typedef EFI_STATUS (EFIAPI *EFI_LOCATE_PROTOCOL)(EFI_GUID *Protocol,
    VOID *Registration, VOID **Interface);

/*
 * EFI_TCG2_PROTOCOL (TCG EFI Protocol Specification, 6): the firmware's
 * TPM 2.0.  HashLogExtendEvent hashes a buffer into a PCR in every active
 * bank and logs the event; SubmitCommand passes a TPM command through,
 * refused (EFI_INVALID_PARAMETER) when its response buffer is larger than
 * the TPM's MaxResponseSize, which GetCapability says: 4096 on Intel's
 * PTT, 1936 on an ST discrete TPM.  The stubs' TPM boot (tpm.c) uses
 * those three.
 */
#define EFI_TCG2_PROTOCOL_GUID \
	{ 0x607f766c, 0x7455, 0x42be, \
	    { 0x93, 0x0b, 0xe4, 0xd7, 0x6d, 0xb2, 0x72, 0x0f } }
#define EV_IPL			0x0000000d	/* an event the loader made */
#define EFI_TCG2_EVENT_HEADER_VERSION	1

typedef struct __attribute__((packed)) {
	UINT32	HeaderSize;		/* this header's: 14 */
	UINT16	HeaderVersion;
	UINT32	PCRIndex;
	UINT32	EventType;
} EFI_TCG2_EVENT_HEADER;

typedef struct __attribute__((packed)) {
	UINT32			Size;	/* all of it, Event's bytes too */
	EFI_TCG2_EVENT_HEADER	Header;
	UINT8			Event[];
} EFI_TCG2_EVENT;

typedef struct {
	UINT8	Size;			/* the caller's, sizeof */
	UINT8	StructureVersion[2];
	UINT8	ProtocolVersion[2];
	UINT32	HashAlgorithmBitmap;
	UINT32	SupportedEventLogs;
	UINT8	TPMPresentFlag;		/* a BOOLEAN */
	UINT16	MaxCommandSize;
	UINT16	MaxResponseSize;
	UINT32	ManufacturerID;
	UINT32	NumberOfPCRBanks;
	UINT32	ActivePcrBanks;
} EFI_TCG2_BOOT_SERVICE_CAPABILITY;

typedef struct _EFI_TCG2_PROTOCOL EFI_TCG2_PROTOCOL;
struct _EFI_TCG2_PROTOCOL {
	EFI_STATUS (EFIAPI *GetCapability)(EFI_TCG2_PROTOCOL *This,
	    EFI_TCG2_BOOT_SERVICE_CAPABILITY *ProtocolCapability);
	VOID	*GetEventLog;
	EFI_STATUS (EFIAPI *HashLogExtendEvent)(EFI_TCG2_PROTOCOL *This,
	    UINT64 Flags, UINT64 DataToHash, UINT64 DataToHashLen,
	    EFI_TCG2_EVENT *EfiTcgEvent);
	EFI_STATUS (EFIAPI *SubmitCommand)(EFI_TCG2_PROTOCOL *This,
	    UINT32 InputParameterBlockSize, UINT8 *InputParameterBlock,
	    UINT32 OutputParameterBlockSize, UINT8 *OutputParameterBlock);
	VOID	*GetActivePcrBanks;
	VOID	*SetActivePcrBanks;
	VOID	*GetResultOfSetActivePcrBanks;
};

/*
 * EFI_RNG_PROTOCOL (UEFI 2.x, 37.5): the firmware's random bytes.
 * byolstub's rng.c asks GetRNG with the default algorithm (NULL).
 */
#define EFI_RNG_PROTOCOL_GUID \
	{ 0x3152bca5, 0xeade, 0x433d, \
	    { 0x86, 0x2e, 0xc0, 0x1c, 0xdc, 0x29, 0x1f, 0x44 } }

typedef struct _EFI_RNG_PROTOCOL EFI_RNG_PROTOCOL;
struct _EFI_RNG_PROTOCOL {
	VOID	*GetInfo;
	EFI_STATUS (EFIAPI *GetRNG)(EFI_RNG_PROTOCOL *This,
	    EFI_GUID *RNGAlgorithm, UINTN RNGValueLength, UINT8 *RNGValue);
};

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
	EFI_LOCATE_DEVICE_PATH	LocateDevicePath;
	VOID		       *InstallConfigurationTable;
	EFI_IMAGE_LOAD		LoadImage;
	EFI_IMAGE_START		StartImage;
	VOID		       *Exit;
	VOID		       *UnloadImage;
	VOID		       *ExitBootServices;
	VOID		       *GetNextMonotonicCount;
	EFI_STALL		Stall;
	EFI_SET_WATCHDOG_TIMER	SetWatchdogTimer;
	VOID		       *ConnectController;
	VOID		       *DisconnectController;
	VOID		       *OpenProtocol;
	VOID		       *CloseProtocol;
	VOID		       *OpenProtocolInformation;
	VOID		       *ProtocolsPerHandle;
	VOID		       *LocateHandleBuffer;
	EFI_LOCATE_PROTOCOL	LocateProtocol;
	EFI_INSTALL_MULTIPLE_PROTOCOL_INTERFACES
				InstallMultipleProtocolInterfaces;
	/* remaining members elided; add in spec order as needed */
};

/*
 * Runtime services: same treatment as boot services -- only GetVariable gets
 * a real signature; the six services before it in the spec are VOID *
 * placeholders that exist solely to land GetVariable at its spec offset (the
 * firmware fills the whole table).  After the 24-byte table header come
 * GetTime, SetTime, GetWakeupTime, SetWakeupTime, SetVirtualAddressMap,
 * ConvertPointer, then GetVariable -- six pointers = 48 bytes, so GetVariable
 * sits at offset 72 (the _Static_assert below is the safety net).  The stub
 * itself uses no variable service: the boot handoff is an appended initrd,
 * not an EFI variable.  Only the chainload test payload calls GetVariable,
 * to prove that no handoff variable exists.
 */
struct _EFI_RUNTIME_SERVICES;
typedef struct _EFI_RUNTIME_SERVICES EFI_RUNTIME_SERVICES;

typedef EFI_STATUS (EFIAPI *EFI_GET_VARIABLE)(CHAR16 *VariableName,
    EFI_GUID *VendorGuid, UINT32 *Attributes, UINTN *DataSize, VOID *Data);

/*
 * The real-time clock (UEFI 2.x, 8.3): byol's TOTP code reads it as
 * UTC.  TimeZone is not read: firmwares and OSes set it with either
 * sign, or set it and keep the clock in UTC (macOS).  swmtool totp on
 * says when the RTC is not the system clock.
 */
typedef struct {
	UINT16	Year;
	UINT8	Month;
	UINT8	Day;
	UINT8	Hour;
	UINT8	Minute;
	UINT8	Second;
	UINT8	Pad1;
	UINT32	Nanosecond;
	INT16	TimeZone;
	UINT8	Daylight;
	UINT8	Pad2;
} EFI_TIME;
typedef EFI_STATUS (EFIAPI *EFI_GET_TIME)(EFI_TIME *Time, VOID *Capabilities);

struct _EFI_RUNTIME_SERVICES {
	EFI_TABLE_HEADER	Hdr;
	EFI_GET_TIME		GetTime;
	VOID		       *SetTime;
	VOID		       *GetWakeupTime;
	VOID		       *SetWakeupTime;
	VOID		       *SetVirtualAddressMap;
	VOID		       *ConvertPointer;
	EFI_GET_VARIABLE	GetVariable;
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
 * The chainload test payload follows ParentHandle to the stub's own
 * loaded image and reads its ImageBase and ImageSize.  Members past
 * ImageSize are elided.
 */
#define EFI_LOADED_IMAGE_PROTOCOL_GUID \
	{ 0x5b1b31a1, 0x9562, 0x11d2, \
	    { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
typedef struct {
	UINT32		Revision;
	EFI_HANDLE	ParentHandle;
	VOID	       *SystemTable;
	EFI_HANDLE	DeviceHandle;
	VOID	       *FilePath;
	VOID	       *Reserved;
	UINT32		LoadOptionsSize;
	VOID	       *LoadOptions;
	VOID	       *ImageBase;
	UINT64		ImageSize;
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
_Static_assert(sizeof(EFI_TIME) == 16, "EFI_TIME");
_Static_assert(offsetof(EFI_RUNTIME_SERVICES, GetVariable) == 72,
    "GetVariable offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, InstallMultipleProtocolInterfaces)
    == 328, "InstallMultipleProtocolInterfaces offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, InstallProtocolInterface) == 128,
    "InstallProtocolInterface offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateDevicePath) == 184,
    "LocateDevicePath offset");
_Static_assert(offsetof(EFI_BOOT_SERVICES, LocateProtocol) == 320,
    "LocateProtocol offset");
_Static_assert(sizeof(EFI_TCG2_EVENT_HEADER) == 14, "TCG2 event header");
_Static_assert(offsetof(EFI_TCG2_EVENT, Event) == 18, "TCG2 event data");
_Static_assert(offsetof(EFI_TCG2_PROTOCOL, SubmitCommand) == 24,
    "SubmitCommand offset");
_Static_assert(offsetof(EFI_TCG2_BOOT_SERVICE_CAPABILITY, MaxResponseSize) ==
    20 && sizeof(EFI_TCG2_BOOT_SERVICE_CAPABILITY) == 36, "TCG2 capability");
_Static_assert(offsetof(EFI_LOAD_FILE2_PROTOCOL, LoadFile) == 0,
    "LoadFile offset");
_Static_assert(sizeof(EFI_DEVICE_PATH_PROTOCOL) == 4, "device path node");
_Static_assert(offsetof(VENDOR_DEVICE_PATH, Guid) == 4, "vendor GUID offset");
_Static_assert(sizeof(VENDOR_DEVICE_PATH) == 20, "vendor node size");
_Static_assert(offsetof(HARDDRIVE_DEVICE_PATH, Signature) == 24,
    "hard-drive Signature offset");
_Static_assert(sizeof(HARDDRIVE_DEVICE_PATH) == 42, "hard-drive node size");
_Static_assert(offsetof(EFI_INITRD_DEVICE_PATH, End) == 20, "END offset");
_Static_assert(sizeof(EFI_INITRD_DEVICE_PATH) == 24, "initrd path size");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, ParentHandle) == 8,
    "ParentHandle offset");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, DeviceHandle) == 24,
    "DeviceHandle offset");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, ImageBase) == 64,
    "ImageBase offset");
_Static_assert(offsetof(EFI_LOADED_IMAGE_PROTOCOL, ImageSize) == 72,
    "ImageSize offset");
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
int    strcmp(const char *, const char *);
int    strncmp(const char *, const char *, size_t);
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
#define ESP_READ_CHUNK	(1U << 20)		/* the most one Read asks for */
EFI_STATUS esp_read(EFI_HANDLE image, EFI_SYSTEM_TABLE *st,
    const CHAR16 *name, UINTN max,
    void **buf_out, UINTN *len_out);
/*
 * The GPT partition GUID of the ESP the stub was loaded from: the last
 * hard-drive node of its device's path, when it names a GPT partition.
 * 0 and guid, or -1 (no path, no such node, an MBR partition).
 */
int	esp_part(EFI_HANDLE image, EFI_SYSTEM_TABLE *st, UINT8 guid[16]);

/*
 * The console (con.c), shared by the loaders.  welcome() wipes the
 * firmware logo to its look's color on black and types the banner and
 * its tagline, then warn when not NULL (pinned_warning: a TEST key).
 * The appliance's loaders are green phosphor; byol's stub is amber, so
 * a byol box is not taken for an appliance.
 */
#define TTY_TEXT_US	20000	/* teletype delay per text character */
void	puts16(EFI_SYSTEM_TABLE *, const CHAR16 *);
void	putc16(EFI_SYSTEM_TABLE *, CHAR16);
void	teletype(EFI_SYSTEM_TABLE *, const CHAR16 *, UINTN);
struct con_look {
	UINTN		 attr;		/* SetAttribute: color on black */
	const CHAR16	*tag;		/* the line under the banner */
};
#define CON_LOOK_APPLIANCE { EFI_LIGHTGREEN | EFI_BACKGROUND_BLACK, \
	u"                      * * *  WELCOME TO THE MACHINE  * * *" }
#define CON_LOOK_BYOL { EFI_BROWN | EFI_BACKGROUND_BLACK, \
	u"                   * * *  BYOL -- BRING YOUR OWN LINUX  * * *" }
void	welcome(EFI_SYSTEM_TABLE *, const struct con_look *, const CHAR16 *);
/*
 * The layout con_read_line reads in: keys.wrap's (struct keys_wrap
 * layout); "", or one no table has: US.
 */
void	con_layout(const char *name);
UINTN	con_read_line(EFI_SYSTEM_TABLE *, char *, UINTN, int);
void	con_drain(EFI_SYSTEM_TABLE *);
void	con_halt(void) __attribute__((noreturn));

/*
 * The loaders' measurements (measure.c).  tpm_tcg2: the firmware's TCG2
 * protocol, or NULL.  tpm_measure hashes a buffer into KEYS_TPM_PCR,
 * what names it in the log; tpm_cap extends it once more, so nothing
 * after it unseals what the boot's values open.  Each 0, or -1: no TPM,
 * or the extend failed.
 */
EFI_TCG2_PROTOCOL *tpm_tcg2(EFI_BOOT_SERVICES *);
int	tpm_measure(EFI_BOOT_SERVICES *, const void *, UINTN, const char *what);
int	tpm_cap(EFI_BOOT_SERVICES *);
/*
 * The TPM's seals (tpm.c): byol's boot (doc/design-byol-tpm.md) and
 * dom0's TOTP codes (doc/design-dom0-tpm.md).  tpm_unseal: the
 * sealed file's secret into out (cap bytes at most), its length in *got,
 * 0; -2 with out zero when the PCRs are not the sealed values; -1 with
 * out zero otherwise.  Not 0: why, the last command sent and the TPM's
 * response code (struct tpm2's cc and rc), 0 when none.  tpm_pcr_read:
 * PCR pcr's SHA-256 value into out (32 bytes), 0, or -1.
 */
int	tpm_unseal(EFI_BOOT_SERVICES *, const void *file, UINTN len,
	    UINT8 *out, UINTN cap, UINTN *got, UINT32 why[2]);
int	tpm_pcr_read(EFI_BOOT_SERVICES *, UINTN pcr, UINT8 *out);
/*
 * The salt's random bytes (rng.c): rng_init names the boot services
 * whose EFI_RNG_PROTOCOL rng_buf asks; rng_buf is lib/libtpm's tpm2_rng,
 * 0, or -1 when neither the CPU nor the firmware gives any.
 */
void	rng_init(EFI_BOOT_SERVICES *);
/* Hidden: tpm.c takes its address, which -fPIC reaches by the GOT else. */
int	rng_buf(VOID *buf, UINTN n) __attribute__((visibility("hidden")));

/* The Linux initrd hand-over (initrd.c). */
int	initrd_foreign(EFI_BOOT_SERVICES *);
int	initrd_offer(EFI_BOOT_SERVICES *, EFI_LOAD_FILE2_PROTOCOL *);

/*
 * The one key this loader trusts, built in (key.c), KEYS_SIGN_PK_LEN bytes:
 * the release key in swmstub, the installer key in swminstall.
 * Hidden: -fPIC reaches a default-visibility datum in another object
 * through the GOT, and ld's i386pep has none -- the load would take the
 * key's first bytes as its address.  Hidden, the reference is PC-relative.
 */
extern const UINT8 pinned_pk[] __attribute__((visibility("hidden")));
/* Nonzero when that key is a TEST key: welcome() says so on the screen. */
extern const int pinned_is_test __attribute__((visibility("hidden")));
extern const int pinned_not_release __attribute__((visibility("hidden")));
/* That key's line for welcome(): a TEST or a nightly key's, or NULL. */
const CHAR16	*pinned_warning(void);

#endif /* SWMSTUB_EFI_H */
