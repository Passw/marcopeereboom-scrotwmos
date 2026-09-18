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
#define EFI_NOT_READY		(EFI_ERROR_BIT | 6)
#define EFI_NOT_FOUND		(EFI_ERROR_BIT | 14)

/* SIMPLE_TEXT_OUTPUT: swmstub only needs OutputString for now. */
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
	EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *, UINT8);
	EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *,
	    CHAR16 *);
	/* remaining members unused; elided until needed */
};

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
 * System table.  Members up to ConOut are placed exactly per the spec
 * (the firmware writes them at these offsets); everything after ConOut
 * is not yet used and is omitted -- add fields here in order as the stub
 * needs them (ConfigurationTable, BootServices, RuntimeServices ...).
 */
typedef struct {
	EFI_TABLE_HEADER		Hdr;
	CHAR16			       *FirmwareVendor;
	UINT32				FirmwareRevision;
	EFI_HANDLE			ConsoleInHandle;
	EFI_SIMPLE_TEXT_INPUT_PROTOCOL *ConIn;
	EFI_HANDLE			ConsoleOutHandle;
	EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
} EFI_SYSTEM_TABLE;

/*
 * Freestanding C runtime (rt.c): the libc symbols a -nostdlib image
 * needs.  memset must keep the standard signature -- gcc emits calls to
 * it by name even under -ffreestanding.
 */
void  *memset(void *, int, size_t);
void   explicit_bzero(void *, size_t);

#endif /* SWMSTUB_EFI_H */
