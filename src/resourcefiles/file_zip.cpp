/*
** file_zip.cpp
**
**---------------------------------------------------------------------------
** Copyright 1998-2009 Randy Heit
** Copyright 2005-2009 Christoph Oelckers
** All rights reserved.
**
** Redistribution and use in source and binary forms, with or without
** modification, are permitted provided that the following conditions
** are met:
**
** 1. Redistributions of source code must retain the above copyright
**    notice, this list of conditions and the following disclaimer.
** 2. Redistributions in binary form must reproduce the above copyright
**    notice, this list of conditions and the following disclaimer in the
**    documentation and/or other materials provided with the distribution.
** 3. The name of the author may not be used to endorse or promote products
**    derived from this software without specific prior written permission.
**
** THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
** IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
** OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
** IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
** INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
** NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
** DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
** THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
** (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
** THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
**---------------------------------------------------------------------------
**
**
*/

#include "resourcefile.h"
#include "cmdlib.h"
#include "templates.h"
#include "v_text.h"
#include "w_wad.h"
#include "w_zip.h"
#include "i_system.h"
#include "ancientzip.h"
#include <set>

#define BUFREADCOMMENT (0x400)

//-----------------------------------------------------------------------
//
// Finds the central directory end record in the end of the file.
// Taken from Quake3 source but the file in question is not GPL'ed. ;)
//
//-----------------------------------------------------------------------

static DWORD Zip_FindCentralDir(FileReader * fin)
{
	unsigned char buf[BUFREADCOMMENT + 4];
	DWORD FileSize;
	DWORD uBackRead;
	DWORD uMaxBack; // maximum size of global comment
	DWORD uPosFound=0;

	fin->Seek(0, SEEK_END);

	FileSize = fin->Tell();
	uMaxBack = MIN<DWORD>(0xffff, FileSize);

	uBackRead = 4;
	while (uBackRead < uMaxBack)
	{
		DWORD uReadSize, uReadPos;
		int i;
		if (uBackRead + BUFREADCOMMENT > uMaxBack) 
			uBackRead = uMaxBack;
		else
			uBackRead += BUFREADCOMMENT;
		uReadPos = FileSize - uBackRead;

		uReadSize = MIN<DWORD>((BUFREADCOMMENT + 4), (FileSize - uReadPos));

		if (fin->Seek(uReadPos, SEEK_SET) != 0) break;

		if (fin->Read(buf, (SDWORD)uReadSize) != (SDWORD)uReadSize) break;

		for (i = (int)uReadSize - 3; (i--) > 0;)
		{
			if (buf[i] == 'P' && buf[i+1] == 'K' && buf[i+2] == 5 && buf[i+3] == 6)
			{
				uPosFound = uReadPos + i;
				break;
			}
		}

		if (uPosFound != 0)
			break;
	}
	return uPosFound;
}

//-----------------------------------------------------------------------
//
// Reads an unaligned little endian 64 bit value.
//
//-----------------------------------------------------------------------

static QWORD Zip_ReadQWord(const void *data)
{
	const BYTE *bytes = (const BYTE *)data;
	QWORD value = 0;

	for (int i = 7; i >= 0; i--)
	{
		value = (value << 8) | bytes[i];
	}
	return value;
}

//-----------------------------------------------------------------------
//
// Location and size of the central directory, gathered from either the
// classic or the Zip64 end record.
//
//-----------------------------------------------------------------------

struct FZipDirectoryInfo
{
	QWORD	NumEntries;
	QWORD	Size;
	QWORD	Offset;
	bool	MultiPart;
	bool	Zip64;
};

//-----------------------------------------------------------------------
//
// Reads the end record(s). endpos is the position of the classic one.
//
//-----------------------------------------------------------------------

static bool Zip_ReadDirectoryInfo(FileReader *fin, DWORD endpos, FZipDirectoryInfo &dir)
{
	FZipEndOfCentralDirectory info;

	fin->Seek(endpos, SEEK_SET);
	if (fin->Read(&info, sizeof(info)) != (long)sizeof(info)) return false;

	dir.NumEntries = (WORD)LittleShort(info.NumEntries);
	dir.Size = (DWORD)LittleLong(info.DirectorySize);
	dir.Offset = (DWORD)LittleLong(info.DirectoryOffset);
	dir.MultiPart = info.NumEntries != info.NumEntriesOnAllDisks || info.FirstDisk != 0 || info.DiskNumber != 0;
	dir.Zip64 = false;

	// If there is a Zip64 end record, its values take precedence. Should it be damaged,
	// just go on with the classic one.
	FZip64EndOfCentralDirectoryLocator locator;
	FZip64EndOfCentralDirectory info64;

	if (endpos < sizeof(locator) + sizeof(info64)) return true;

	fin->Seek(endpos - (long)sizeof(locator), SEEK_SET);
	if (fin->Read(&locator, sizeof(locator)) != (long)sizeof(locator)) return true;
	if (locator.Magic != ZIP64_LOCATOR) return true;

	QWORD pos64 = Zip_ReadQWord(&locator.EndRecordOffset);
	if (pos64 > endpos - sizeof(locator) - sizeof(info64)) return true;

	fin->Seek((long)pos64, SEEK_SET);
	if (fin->Read(&info64, sizeof(info64)) != (long)sizeof(info64)) return true;
	if (info64.Magic != ZIP64_ENDOFDIR) return true;

	dir.NumEntries = Zip_ReadQWord(&info64.NumEntries);
	dir.Size = Zip_ReadQWord(&info64.DirectorySize);
	dir.Offset = Zip_ReadQWord(&info64.DirectoryOffset);
	dir.MultiPart = dir.NumEntries != Zip_ReadQWord(&info64.NumEntriesOnAllDisks) || info64.FirstDisk != 0 || info64.DiskNumber != 0;
	dir.Zip64 = true;
	return true;
}

//-----------------------------------------------------------------------
//
// Returns the size of a central directory entry, including all of its
// variable length parts, or 0 if there's no valid entry at this place.
//
//-----------------------------------------------------------------------

static DWORD Zip_GetEntrySize(const char *dirptr, const char *dirend)
{
	if ((size_t)(dirend - dirptr) < sizeof(FZipCentralDirectoryInfo)) return 0;

	const FZipCentralDirectoryInfo *zip_fh = (const FZipCentralDirectoryInfo *)dirptr;
	if (zip_fh->Magic != ZIP_CENTRALFILE) return 0;

	DWORD size = sizeof(FZipCentralDirectoryInfo) +
				 (WORD)LittleShort(zip_fh->NameLength) +
				 (WORD)LittleShort(zip_fh->ExtraLength) +
				 (WORD)LittleShort(zip_fh->CommentLength);

	return size <= (size_t)(dirend - dirptr) ? size : 0;
}

//-----------------------------------------------------------------------
//
// Gets the sizes and the offset of a central directory entry. Any of them
// that's set to 0xffffffff is stored in the Zip64 extra field instead.
// Returns false if something is larger than what the engine can handle.
//
//-----------------------------------------------------------------------

static bool Zip_GetEntryLocation(const FZipCentralDirectoryInfo *zip_fh, int &size, int &compressedsize, int &offset)
{
	// This is the order in which they are stored in the extra field.
	QWORD values[3] =
	{
		(DWORD)LittleLong(zip_fh->UncompressedSize),
		(DWORD)LittleLong(zip_fh->CompressedSize),
		(DWORD)LittleLong(zip_fh->LocalHeaderOffset)
	};

	const BYTE *extra = (const BYTE *)(zip_fh + 1) + (WORD)LittleShort(zip_fh->NameLength);
	int extraleft = (WORD)LittleShort(zip_fh->ExtraLength);

	while (extraleft >= 4)
	{
		int id = extra[0] | (extra[1] << 8);
		int len = extra[2] | (extra[3] << 8);

		extra += 4;
		extraleft -= 4;
		if (len > extraleft) break;

		if (id == ZIP64_EXTRAFIELD)
		{
			const BYTE *field = extra;
			for (int i = 0; i < 3; i++)
			{
				if (values[i] == 0xffffffff && field + 8 <= extra + len)
				{
					values[i] = Zip_ReadQWord(field);
					field += 8;
				}
			}
			break;
		}
		extra += len;
		extraleft -= len;
	}

	if (values[0] > 0x7fffffff || values[1] > 0x7fffffff || values[2] > 0x7fffffff) return false;

	size = (int)values[0];
	compressedsize = (int)values[1];
	offset = (int)values[2];
	return true;
}

// Case insensitive sorting for sets of file names.
struct FZipNameLess
{
	bool operator() (const FString &a, const FString &b) const { return a.CompareNoCase(b) < 0; }
};


enum
{
	LUMPFZIP_NEEDFILESTART = 128
};

//==========================================================================
//
// Zip Lump
//
//==========================================================================

struct FZipLump : public FResourceLump
{
	WORD	GPFlags;
	BYTE	Method;
	int		CompressedSize;
	int		Position;

	virtual FileReader *GetReader();
	virtual int FillCache();

private:
	void SetLumpAddress();
	virtual int GetFileOffset() 
	{ 
		if (Method != METHOD_STORED) return -1;
		if (Flags & LUMPFZIP_NEEDFILESTART) SetLumpAddress(); return Position; 
	}
};


//==========================================================================
//
// Zip file
//
//==========================================================================

class FZipFile : public FResourceFile
{
	FZipLump *Lumps;

	static int STACK_ARGS lumpcmp(const void * a, const void * b);

public:
	FZipFile(const char * filename, FileReader *file);
	virtual ~FZipFile();
	bool Open(bool quiet);
	virtual FResourceLump *GetLump(int no) { return ((unsigned)no < NumLumps)? &Lumps[no] : NULL; }
};



int STACK_ARGS FZipFile::lumpcmp(const void * a, const void * b)
{
	FZipLump * rec1 = (FZipLump *)a;
	FZipLump * rec2 = (FZipLump *)b;

	return stricmp(rec1->FullName, rec2->FullName);
}


//==========================================================================
//
// Zip file
//
//==========================================================================

FZipFile::FZipFile(const char * filename, FileReader *file)
: FResourceFile(filename, file)
{
	Lumps = NULL;
}

bool FZipFile::Open(bool quiet)
{
	DWORD centraldir = Zip_FindCentralDir(Reader);
	FZipDirectoryInfo info;
	int skipped = 0;

	Lumps = NULL;

	if (centraldir == 0)
	{
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: ZIP file corrupt!\n", Filename);
		return false;
	}

	// Read the central directory info.
	if (!Zip_ReadDirectoryInfo(Reader, centraldir, info))
	{
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: ZIP file corrupt!\n", Filename);
		return false;
	}

	// No multi-disk zips!
	if (info.MultiPart)
	{
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: Multipart Zip files are not supported.\n", Filename);
		return false;
	}

	// The central directory must be inside the file.
	const QWORD filesize = (QWORD)Reader->GetLength();
	if (info.Offset > filesize || info.Size > filesize - info.Offset || info.Size > 0x7fffffff)
	{
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: Central directory corrupted.", Filename);
		return false;
	}

	// Load the entire central directory. Too bad that this contains variable length entries...
	int dirsize = (int)info.Size;
	void *directory = malloc(dirsize);
	Reader->Seek((long)info.Offset, SEEK_SET);
	if (Reader->Read(directory, dirsize) != dirsize)
	{
		free(directory);
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: Central directory corrupted.", Filename);
		return false;
	}

	// Count how many entries there really are. Programs that don't support Zip64 still create
	// archives with more than 65535 entries, but the number in the end record is wrong then
	// because it only has 16 bits. In that case the directory itself is the only reliable source.
	const char *dirend = (const char*)directory + dirsize;
	DWORD numentries = 0;
	DWORD entrysize;
	for (const char *p = (const char*)directory; (entrysize = Zip_GetEntrySize(p, dirend)) != 0; p += entrysize)
	{
		numentries++;
	}

	if (!info.Zip64 && numentries > 0xffff)
	{
		info.NumEntries = numentries;
	}

	if (info.NumEntries > numentries)	// Some directory entries are damaged or go beyond the end of the directory.
	{
		free(directory);
		if (!quiet) Printf(TEXTCOLOR_RED "\n%s: Central directory corrupted.", Filename);
		return false;
	}

	NumLumps = (DWORD)info.NumEntries;
	Lumps = new FZipLump[NumLumps];

	// [AK] Store the names of all the lumps in the current directory.
	std::set<FString, FZipNameLess> oldNames;
	FString currentDirectory;

	char *dirptr = (char*)directory;
	FZipLump *lump_p = Lumps;
	for (DWORD i = 0; i < NumLumps; i++)
	{
		FZipCentralDirectoryInfo *zip_fh = (FZipCentralDirectoryInfo *)dirptr;

		int len = LittleShort(zip_fh->NameLength);
		FString name(dirptr + sizeof(FZipCentralDirectoryInfo), len);
		dirptr += Zip_GetEntrySize(dirptr, dirend);	// This has already been validated above.

		int size, compressedsize, offset;
		bool supported = Zip_GetEntryLocation(zip_fh, size, compressedsize, offset);

		// skip Directories
		if (name[len - 1] == '/' && supported && size == 0) 
		{
			skipped++;
			continue;
		}

		// Ignore unknown compression formats
		zip_fh->Method = LittleShort(zip_fh->Method);
		if (zip_fh->Method != METHOD_STORED &&
			zip_fh->Method != METHOD_DEFLATE &&
			zip_fh->Method != METHOD_LZMA &&
			zip_fh->Method != METHOD_BZIP2 &&
			zip_fh->Method != METHOD_IMPLODE &&
			zip_fh->Method != METHOD_SHRINK)
		{
			if (!quiet) Printf(TEXTCOLOR_YELLOW "\n%s: '%s' uses an unsupported compression algorithm (#%d).\n", Filename, name.GetChars(), zip_fh->Method);
			skipped++;
			continue;
		}
		// Also ignore encrypted entries
		zip_fh->Flags = LittleShort(zip_fh->Flags);
		if (zip_fh->Flags & ZF_ENCRYPTED)
		{
			if (!quiet) Printf(TEXTCOLOR_YELLOW "\n%s: '%s' is encrypted. Encryption is not supported.\n", Filename, name.GetChars());
			skipped++;
			continue;
		}

		// Ignore everything the engine cannot address
		if (!supported)
		{
			if (!quiet) Printf(TEXTCOLOR_YELLOW "\n%s: '%s' is too large or located beyond the 2 GB limit.\n", Filename, name.GetChars());
			skipped++;
			continue;
		}

		FixPathSeperator(name);
		name.ToLower();

		lump_p->LumpNameSetup(name);
		lump_p->LumpSize = size;
		lump_p->Owner = this;
		// The start of the Reader will be determined the first time it is accessed.
		lump_p->Flags = LUMPF_ZIPFILE | LUMPFZIP_NEEDFILESTART;
		lump_p->Method = BYTE(zip_fh->Method);
		lump_p->GPFlags = zip_fh->Flags;
		lump_p->CompressedSize = compressedsize;
		lump_p->Position = offset;
		lump_p->CheckEmbedded();

		// Ignore some very specific names
		if (0 == stricmp("dehacked.exe", name))
		{
			memset(lump_p->Name, 0, sizeof(lump_p->Name));
		}

		// [AK] Get the full name of the directory that the lump is located in.
		const char *directory = strrchr(name, '/');
		FString directoryName = "/";

		if (directory != NULL)
		{
			directoryName = name.Left(ULONG(directory - name.GetChars()));
		}

		// [AK] Check if we're in the same directory. If not, clear the list of old lump names.
		if ((currentDirectory.IsEmpty()) || (currentDirectory.CompareNoCase(directoryName) != 0))
		{
			oldNames.clear();
			currentDirectory = directoryName;
		}

		// [AK] Add this lump name to the list, and check for any duplicate lumps in the current directory.
		// A set is used because directories can have more than 65535 files, so comparing every name with
		// all of the others would take way too long.
		if (!oldNames.insert(name).second)
		{
			const char *shortenedFilename = strrchr(Filename, '/');
			if (shortenedFilename != NULL) shortenedFilename++;

			const char *actualFilename = shortenedFilename != NULL ? shortenedFilename : Filename;
			bool addDuplicate = true;

			// [AK] To keep the list of duplicate lumps as small as possible, first check if this
			// particular lump isn't already on the list. If not, add it to the list then.
			for (unsigned int j = 0; j < DuplicateLumps.Size(); j++)
			{
				if ((DuplicateLumps[j].CompareNoCase(lump_p->FullName) == 0) && (DuplicateLumpFilenames[j].CompareNoCase(actualFilename) == 0 ))
				{
					addDuplicate = false;
					break;
				}
			}

			if (addDuplicate)
			{
				DuplicateLumps.Push(lump_p->FullName);
				DuplicateLumpFilenames.Push(actualFilename);
			}
		}

		lump_p++;
	}
	// Resize the lump record array to its actual size
	NumLumps -= skipped;
	free(directory);

	if (!quiet) Printf(TEXTCOLOR_NORMAL ", %d lumps\n", NumLumps);
	
	// Entries in Zips are sorted alphabetically.
	qsort(Lumps, NumLumps, sizeof(FZipLump), lumpcmp);
	return true;
}

//==========================================================================
//
// Zip file
//
//==========================================================================

FZipFile::~FZipFile()
{
	if (Lumps != NULL) delete [] Lumps;
}

//==========================================================================
//
// SetLumpAddress
//
//==========================================================================

void FZipLump::SetLumpAddress()
{
	// This file is inside a zip and has not been opened before.
	// Position points to the start of the local file header, which we must
	// read and skip so that we can get to the actual file data.
	FZipLocalFileHeader localHeader;
	int skiplen;

	FileReader *file = Owner->Reader;

	file->Seek(Position, SEEK_SET);
	file->Read(&localHeader, sizeof(localHeader));
	skiplen = LittleShort(localHeader.NameLength) + LittleShort(localHeader.ExtraLength);
	Position += sizeof(localHeader) + skiplen;
	Flags &= ~LUMPFZIP_NEEDFILESTART;
}

//==========================================================================
//
// Get reader (only returns non-NULL if not encrypted)
//
//==========================================================================

FileReader *FZipLump::GetReader()
{
	// Don't return the reader if this lump is encrypted
	// In that case always force caching of the lump
	if (Method == METHOD_STORED)
	{
		if (Flags & LUMPFZIP_NEEDFILESTART) SetLumpAddress();
		Owner->Reader->Seek(Position, SEEK_SET);
		return Owner->Reader;
	}
	else return NULL;	
}

//==========================================================================
//
// Fills the lump cache and performs decompression
//
//==========================================================================

int FZipLump::FillCache()
{
	if (Flags & LUMPFZIP_NEEDFILESTART) SetLumpAddress();
	const char *buffer;

	if (Method == METHOD_STORED && (buffer = Owner->Reader->GetBuffer()) != NULL)
	{
		// This is an in-memory file so the cache can point directly to the file's data.
		Cache = const_cast<char*>(buffer) + Position;
		RefCount = -1;
		return -1;
	}

	Owner->Reader->Seek(Position, SEEK_SET);
	Cache = new char[LumpSize];
	switch (Method)
	{
		case METHOD_STORED:
		{
			Owner->Reader->Read(Cache, LumpSize);
			break;
		}

		case METHOD_DEFLATE:
		{
			FileReaderZ frz(*Owner->Reader, true);
			frz.Read(Cache, LumpSize);
			break;
		}

		case METHOD_BZIP2:
		{
			FileReaderBZ2 frz(*Owner->Reader);
			frz.Read(Cache, LumpSize);
			break;
		}

		case METHOD_LZMA:
		{
			FileReaderLZMA frz(*Owner->Reader, LumpSize, true);
			frz.Read(Cache, LumpSize);
			break;
		}

		case METHOD_IMPLODE:
		{
			FZipExploder exploder;
			exploder.Explode((unsigned char *)Cache, LumpSize, Owner->Reader, CompressedSize, GPFlags);
			break;
		}

		case METHOD_SHRINK:
		{
			ShrinkLoop((unsigned char *)Cache, LumpSize, Owner->Reader, CompressedSize);
			break;
		}

		default:
			assert(0);
			return 0;
	}
	RefCount = 1;
	return 1;
}


//==========================================================================
//
// File open
//
//==========================================================================

FResourceFile *CheckZip(const char *filename, FileReader *file, bool quiet)
{
	char head[4];

	if (file->GetLength() >= (long)sizeof(FZipLocalFileHeader))
	{
		file->Seek(0, SEEK_SET);
		file->Read(&head, 4);
		file->Seek(0, SEEK_SET);
		if (!memcmp(head, "PK\x3\x4", 4))
		{
			FResourceFile *rf = new FZipFile(filename, file);
			if (rf->Open(quiet)) return rf;

			rf->Reader = NULL; // to avoid destruction of reader
			delete rf;
		}
	}
	return NULL;
}



