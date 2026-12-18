// Copyright (C) 1998-2024 Object Vision b.v. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "RtcPCH.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "ser/FileStreamBuff.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"

// *****************************************************************************
// Section:     Basic streambuffer Interface
// *****************************************************************************

SharedStr ConvertFileName(WeakStr fileName)
{
	return ConvertDmsFileName(fileName);
}

/********** FileOutStreamBuff Implementation **********/

FileOutStreamBuff::FileOutStreamBuff(WeakStr fileName, bool isAsciiFile, bool mustAppend)
	:	m_FileName((GetWritePermission(fileName), fileName))
	,	m_ofstream(
			// On MSVC, std::ofstream(const char*) interprets the path as the
			// active code page; non-ASCII filenames break. Use the wchar_t*
			// overload via Utf8_2_wchar so UTF-8 paths are handled correctly.
			// See #1101 for the original symptom of this antipattern.
#if defined(_MSC_VER)
			Utf8_2_wchar(ConvertFileName(fileName).c_str()).get()
#else
			ConvertFileName(fileName).c_str()
#endif
		,	std::ios_base::openmode(std::ios::out | (isAsciiFile ? 0 : std::ios::binary) | (mustAppend ? std::ios::app : 0)
		))
{
}

FileOutStreamBuff::~FileOutStreamBuff()
{
}

void FileOutStreamBuff::WriteBytes(const Byte* data, streamsize_t size)
{
	if (!size) return;
	m_ByteCount += size;
	m_ofstream.write(data, size);
}

void FileOutStreamBuff::Flush()
{
	if (m_ofstream.is_open())
		m_ofstream.flush();
}

// RTC-A05: an open that failed, and a write or a flush that failed on a full disk or a lost share, threw
// nothing, so an MMD dictionary or an export was silently missing or truncated. MappedFileOutStreamBuff, in
// this file as well, throws on both.
void FileOutStreamBuff::Close()
{
	if (m_Closed)
		return;
	m_Closed = true;
	bool wasOpen = m_ofstream.is_open();
	if (wasOpen)
		m_ofstream.close(); // flushes, and sets failbit when that fails
	if (!wasOpen)
		throwErrorF("FileOutStreamBuff", "{} could not be opened for writing; check that its folder exists and can be written", m_FileName);
	if (m_ofstream.fail())
		throwErrorF("FileOutStreamBuff", "writing {} failed; the disk may be full or the share unavailable", m_FileName);
}

streamsize_t FileOutStreamBuff::CurrPos() const
{
	return m_ByteCount;
}

WeakStr FileOutStreamBuff::FileName()
{
	return m_FileName;
}

bool FileOutStreamBuff::IsOpen() const
{
	return m_ofstream.is_open();
}

/********** FileInpStreamBuff Implementation **********/

FileInpStreamBuff::FileInpStreamBuff(WeakStr fileName, bool isAsciiFile)
	:	m_ByteCount(0)
	,	m_FileName(fileName)
	,	m_ifstream(
#if defined(_MSC_VER)
			Utf8_2_wchar(ConvertFileName(fileName).c_str()).get(),
#else
			ConvertFileName(fileName).c_str(),
#endif
			(isAsciiFile)
				?	(std::ios::in)
				:	(std::ios::in | std::ios::binary)
		)
{
}

FileInpStreamBuff::~FileInpStreamBuff()
{
}

void FileInpStreamBuff::ReadBytes(Byte* data, streamsize_t size) const
{
	m_ifstream.read(data, size);
	streamsize_t count = m_ifstream.gcount();
	assert(count <=size);
	m_ByteCount += count;
	if (count < size)
		fast_fill(data+count, data+size, EOF);
}

streamsize_t FileInpStreamBuff::CurrPos() const
{
	return m_ByteCount;
}

WeakStr FileInpStreamBuff::FileName()
{
	return m_FileName;
}

bool FileInpStreamBuff::IsOpen() const
{
	return m_ifstream.is_open();
}

/********** MappedFileInpStreamBuff Implementation **********/

MappedFileInpStreamBuff::MappedFileInpStreamBuff(WeakStr fileName, bool throwOnOpenError, bool doRetry)
	:	m_FileName(fileName)
{
	auto cmfh = std::make_shared<ConstMappedFileHandle>(fileName, throwOnOpenError, doRetry);
	m_FileView = ConstFileViewHandle(cmfh, 0, -1, -1);
	m_FileView.MapView();
	if (IsOpen())
		m_Curr = m_FileView.DataBegin();
}



MappedFileInpStreamBuff::~MappedFileInpStreamBuff()
{
	m_FileView.UnmapView();
}

void MappedFileInpStreamBuff::ReadBytes(Byte* data, streamsize_t size) const
{
	SizeT restSize = m_FileView.DataEnd() - m_Curr;
	if (restSize < size)
	{
		fast_fill(data+restSize, data + size, EOF);
		size = restSize;
	}
	CharPtr next = m_Curr + size;
	fast_copy_no_alias(m_Curr, next, data);
	m_Curr = next;
}

streamsize_t MappedFileInpStreamBuff::CurrPos() const
{
	return m_Curr - m_FileView.DataBegin();
}

WeakStr MappedFileInpStreamBuff::FileName()
{
	return m_FileName;
}

bool MappedFileInpStreamBuff::IsOpen() const
{
	return m_FileView.IsUsable();
}

/********** MappedFileOutStreamBuff Implementation **********/

MappedFileOutStreamBuff::MappedFileOutStreamBuff(WeakStr fileName, streamsize_t nrBytes)
	:	m_FileName(fileName)
{
	auto mfh = std::make_shared<MappedFileHandle>();
	mfh->OpenRw(fileName, nrBytes, dms_rw_mode::write_only_all, false);
	m_FileView = FileViewHandle(mfh, 0, nrBytes, nrBytes);
	m_FileView.MapView(true);

	dms_assert(nrBytes);
	m_Curr = m_FileView.DataBegin();
	if (!IsOpen())
		throwErrorF("MappedFileOutStream", "Cannot open file {} for writing", fileName);
}

MappedFileOutStreamBuff::~MappedFileOutStreamBuff()
{}

void MappedFileOutStreamBuff::WriteBytes(const Byte* data, streamsize_t size)
{
	streamsize_t restSize = m_FileView.DataEnd() - m_Curr;
	if (restSize < size)
		throwErrorF("MappedFileOutStream", "Cannot write {} bytes to {} after pos {} since it has size {}",
			AsString(size).c_str(), m_FileName.c_str(), 
			AsString(m_Curr - m_FileView.DataBegin()).c_str(), 
			AsString(m_FileView.GetViewCapacity()).c_str()
		);
	memcpy(m_Curr, data, size);
	m_Curr += size;
}

streamsize_t MappedFileOutStreamBuff::CurrPos() const
{
	return m_Curr - m_FileView.DataBegin();
}

WeakStr MappedFileOutStreamBuff::FileName()
{
	return m_FileName;
}

bool MappedFileOutStreamBuff::IsOpen() const
{
	return m_FileView.DataEnd()- m_FileView.DataBegin();
}

//----------------------------------------------------------------------
// Creating and reading OutStreamBuff's Interface functions
//----------------------------------------------------------------------

#include "StreamBuffInterface.h"
#include "dbg/DmsCatch.h"

RTC_CALL FileOutStreamBuff*
DMS_CONV DMS_FileOutStreamBuff_Create(CharPtr fileName, bool isAsciiFile)
{
	DMS_CALL_BEGIN

		return new FileOutStreamBuff(ConvertDosFileName(SharedStr(fileName MG_DEBUG_ALLOCATOR_SRC("DMS_FileOutStreamBuff_Create"))), isAsciiFile, false);

	DMS_CALL_END
	return nullptr;
}


