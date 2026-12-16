#ifndef __W_ZIP
#define __W_ZIP

#pragma pack(1)
// FZipCentralInfo
struct FZipEndOfCentralDirectory
{
	DWORD	Magic;
	WORD	DiskNumber;
	WORD	FirstDisk;
	WORD	NumEntries;
	WORD	NumEntriesOnAllDisks;
	DWORD	DirectorySize;
	DWORD	DirectoryOffset;
	WORD	ZipCommentLength;
};

// [Zip64] The classic end record only has 16 bits for the number of entries. Archives
// with more entries than that have this additional record, which is found through the
// locator that directly precedes the classic end record.
struct FZip64EndOfCentralDirectory
{
	DWORD	Magic;
	QWORD	RecordSize;			// Size of the rest of this record
	BYTE	VersionMadeBy[2];
	BYTE	VersionToExtract[2];
	DWORD	DiskNumber;
	DWORD	FirstDisk;
	QWORD	NumEntries;
	QWORD	NumEntriesOnAllDisks;
	QWORD	DirectorySize;
	QWORD	DirectoryOffset;
};

struct FZip64EndOfCentralDirectoryLocator
{
	DWORD	Magic;
	DWORD	EndRecordDisk;
	QWORD	EndRecordOffset;
	DWORD	NumDisks;
};

// FZipFileInfo
struct FZipCentralDirectoryInfo
{
	DWORD	Magic;
	BYTE	VersionMadeBy[2];
	BYTE	VersionToExtract[2];
	WORD	Flags;
	WORD	Method;
	WORD	ModTime;
	WORD	ModDate;
	DWORD	CRC32;
	DWORD	CompressedSize;
	DWORD	UncompressedSize;
	WORD	NameLength;
	WORD	ExtraLength;
	WORD	CommentLength;
	WORD	StartingDiskNumber;
	WORD	InternalAttributes;
	DWORD	ExternalAttributes;
	DWORD	LocalHeaderOffset;
	// file name and other variable length info follows
};

// FZipLocalHeader
struct FZipLocalFileHeader
{
	DWORD	Magic;
	BYTE	VersionToExtract[2];
	WORD	Flags;
	WORD	Method;
	WORD	ModTime;
	WORD	ModDate;
	DWORD	CRC32;
	DWORD	CompressedSize;
	DWORD	UncompressedSize;
	WORD	NameLength;
	WORD	ExtraLength;
	// file name and other variable length info follows
};


#pragma pack()

#define ZIP_LOCALFILE	MAKE_ID('P','K',3,4)
#define ZIP_CENTRALFILE	MAKE_ID('P','K',1,2)
#define ZIP_ENDOFDIR	MAKE_ID('P','K',5,6)
#define ZIP64_ENDOFDIR	MAKE_ID('P','K',6,6)
#define ZIP64_LOCATOR	MAKE_ID('P','K',6,7)

// ID of the extra field with the 64 bit sizes and offset of a directory entry.
#define ZIP64_EXTRAFIELD	0x0001

#define METHOD_STORED	0
#define METHOD_SHRINK	1
#define METHOD_IMPLODE	6
#define METHOD_DEFLATE	8
#define METHOD_BZIP2	12
#define METHOD_LZMA		14
#define METHOD_PPMD		98

// File header flags.
#define ZF_ENCRYPTED			0x1

#endif
