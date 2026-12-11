// Copyright (C) 1998-2026 Object Vision B.V. 
// License: GNU GPL 3
/////////////////////////////////////////////////////////////////////////////

#include "StoragePCH.h"
#include "ImplMain.h"

#if defined(CC_PRAGMAHDRSTOP)
#pragma hdrstop
#endif //defined(CC_PRAGMAHDRSTOP)

#include "TifImp.h"

#include "cpc/EndianConversions.h"
#include "dbg/SeverityType.h"
#include "vt/BaseBounds.h"
#include "geom/PointOrder.h"
#include "ptr/SharedStr.h"
#include "utl/Environment.h"
#include "utl/FileSystem.h"
#include "utl/FixedBufferFormat.h"
#include "mci/ValueClassID.h"
#include "mci/ValueClass.h"

#include <tiff.h> // See http://www.libtiff.org/man/TIFFGetField.3t.html for TIFFTAG specification
#include <tiffio.h> 
#include "VersionComponent.h"

VersionComponent s_TiffVC(TIFFGetVersion() );

thread_local TifErrorFrame* sl_CurrTifErrorFrame = nullptr;

void TiffError2DmsException(CharPtr errType, CharPtr errFormat, va_list lst)
{
	auto cef = sl_CurrTifErrorFrame;
	if (cef && cef->m_ErrType == nullptr)
	{
		cef->m_ErrType = errType;
		cef->m_Msg = myVSSPrintF(errFormat, lst);
	}
}

void TiffWarning2Report(CharPtr errType, CharPtr errFormat, va_list lst)
{
	#if defined(MG_DEBUG)
	if (strncmp(errFormat, "unknown field", 13))
		reportD(SeverityTypeID::ST_MinorTrace, errType, myVSSPrintF(errFormat, lst).c_str());
	#endif
}

TifErrorFrame::TifErrorFrame()
	: m_PrevFrame( sl_CurrTifErrorFrame )
{
	TIFFSetErrorHandler(TiffError2DmsException);
	TIFFSetWarningHandler(TiffWarning2Report);

	sl_CurrTifErrorFrame = this;
}

TifErrorFrame::~TifErrorFrame()
{
	sl_CurrTifErrorFrame = m_PrevFrame;
}

void TifErrorFrame::ThrowUpWhateverCameUp()
{
	auto errType = m_ErrType;
	ReleaseError();
	if (errType)
		throwErrorD(errType, m_Msg.c_str());
}

void TifErrorFrame::ReleaseError()
{
	m_ErrType = nullptr;
}




TifImp::TifImp()
{
	TIFFSetErrorHandler  (TiffError2DmsException);
	TIFFSetWarningHandler(TiffWarning2Report);
};

TifImp::~TifImp()
{
	Close();
};

bool TifImp::Open(WeakStr name, TifFileMode mode)
{
	TifErrorFrame errFrame;

	if (IsOpen() && m_Mode != mode )
		Close();
	if (!IsOpen())
	{
		if ((mode == TifFileMode::READ)
			? !OpenForRead(name)
			: !OpenForWriteDirect(name)
			)
		{
			errFrame.ThrowUpWhateverCameUp();
			return false;
		}
		m_Mode = mode;
	}
	errFrame.ReleaseError();
	return true;
};

bool TifImp::IsOpen()
{
	return m_TiffHandle;
}

bool TifImp::Close()
{
	if (m_TiffHandle != nullptr)
	{
		TifErrorFrame errFrame;
	
		TIFFClose(m_TiffHandle);

		errFrame.ReleaseError();
	}
	m_TiffHandle = nullptr;
	return true;
};

//  ---------------------------------------------------------------------------

bool TifImp::IsTrueColorImage()
{
	uint16_t result;
	return (TIFFGetField(m_TiffHandle, TIFFTAG_PHOTOMETRIC, &result) ==  1)
		&& (result == PHOTOMETRIC_RGB);
}

bool TifImp::IsPalettedImage()
{
	uint16_t result;
	return (TIFFGetField(m_TiffHandle, TIFFTAG_PHOTOMETRIC, &result) == 1)
		&& (result == PHOTOMETRIC_PALETTE);
}

UInt32 TifImp::GetWidth() const
{
	dms_assert(m_TiffHandle);

	UInt32 result = 0;
	TIFFGetField(m_TiffHandle, TIFFTAG_IMAGEWIDTH, &result);
	return result;
};


UInt32 TifImp::GetHeight() const
{
	dms_assert(m_TiffHandle);

	UInt32 result = 0;
	TIFFGetField(m_TiffHandle, TIFFTAG_IMAGELENGTH, &result);
	return result;
};

UPoint TifImp::GetSize() const
{ 
	return shp2dms_order(GetWidth(), GetHeight());
}

Float32 TifImp::GetXRes() const
{
	float xres = 0;
	TIFFGetField(m_TiffHandle, TIFFTAG_XRESOLUTION, &xres);
	return xres;
}

Float32 TifImp::GetYRes() const
{
	float yres = 0;
	TIFFGetField(m_TiffHandle, TIFFTAG_YRESOLUTION, &yres);
	return yres;
}

constexpr uint32_t TIFFTAG_ModelTiePointTag = 33922; // TIFFTAG_GEOTIEPOINTS
constexpr uint32_t TIFFTAG_ModelPixelScaleTag = 33550; // TIFFTAG_GEOPIXELSCALE
constexpr uint32_t TIFFTAG_ModelTransformationTag = 34264; // TIFFTAG_GEOTRANSMATRIX
STGIMPL_CALL std::vector<Float64> TifImp::GetImageToWorldTransform() const
{
	// See section GeoTIFF Tags for Coordinate Transformations 2.6.1: http://geotiff.maptools.org/spec/geotiff2.6.html
	
	// Read affine transform from TIFFTAG_ModelTransformationTag
	std::vector<Float64> final_transform;

	/*
	|-   -|     |-                 -|  |-   -|
	|  X  |     |   a   b   0   d   |  |  I  |
	|     |     |                   |  |     |
	|  Y  |     |   e   f   0   h   |  |  J  |
	|     |  =  |                   |  |     |
	|  Z  |     |   0   0   0   0   |  |  K  |
	|     |     |                   |  |     |
	|  1  |     |   0   0   0   1   |  |  1  |
	|-   -|     |-                 -|  |-   -|
	*/

	// Tag 34264 is a pass-count field, both when libgeotiff or GDAL registered it (TIFF_VARIABLE)
	// and when libtiff made it an anonymous field (TIFF_VARIABLE2): TIFFGetField writes the count
	// through the first vararg and the data pointer through the second, as for the tie-point and
	// pixel-scale tags below. Passing only a double* stored the count in the first bytes of that
	// buffer and the pointer through a vararg that was never passed, and every rotated GeoTIFF
	// got a georeference of zeros. The count is a uint16 under the registered definition and a
	// uint32 under the anonymous one; a zero-initialised uint32 receives both on a little-endian
	// machine.
	uint32_t transformCount = 0;
	double* transformData = nullptr;
	auto result = TIFFGetField(m_TiffHandle, TIFFTAG_ModelTransformationTag, &transformCount, &transformData); // https://www.awaresystems.be/imaging/tiff/tifftags/modeltransformationtag.html
	if (result && transformCount == 16 && transformData)
	{
		final_transform.push_back(transformData[0]); // a: pixel size in the x-direction in map units
		final_transform.push_back(transformData[1]); // b: rotation about y-axis
		final_transform.push_back(transformData[4]); // e: rotation about x-axis
		final_transform.push_back(-transformData[5]); // f: pixel size in the y-direction in map in map units
		final_transform.push_back(transformData[3]); // d: x-coordinate of the upper left corner of the image
		final_transform.push_back(transformData[7]); // h: y-coordinate of the upper left corner of the image

		return final_transform;
	}

	// Read affine transform from TIFFTAG_ModelTiePointTag and TIFFTAG_ModelPixelScaleTag
	double * data_tie = nullptr;
	uint32_t count = 0;
	auto statusT = TIFFGetField(m_TiffHandle, TIFFTAG_ModelTiePointTag, &count, &data_tie);
	if (!statusT || count!=6)
		return final_transform;
	
	double * data_scale = nullptr;
	auto statusS = TIFFGetField(m_TiffHandle, TIFFTAG_ModelPixelScaleTag, &count, &data_scale);
	if (!statusS || count!=3 || !data_scale)
		return final_transform;

	final_transform.push_back(data_scale[0]); // a: pixel size in the x-direction in map units
	final_transform.push_back(0.0);			  // b: rotation about y-axis
	final_transform.push_back(0.0);			  // e: rotation about x-axis
	final_transform.push_back(-data_scale[1]); // f: pixel size in the y-direction in map in map units
	final_transform.push_back(data_tie[3]);  // d: x-coordinate of the upper left corner of the image
	final_transform.push_back(data_tie[4]);  // h: y-coordinate of the upper left corner of the image

	return final_transform;
}

bool TifImp::HasColorTable() const
{
	dms_assert(m_TiffHandle);
	uint16_t* rcmap, * gcmap, * bcmap;
	return
		(GetNrBitsPerPixel() <= MAX_BITS_PAL)
		&& (TIFFGetField(m_TiffHandle, TIFFTAG_COLORMAP, &rcmap, &gcmap, &bcmap));
}

// The SampleFormat tag is optional (the TIFF specification defaults it to unsigned integer). When it
// is absent, the configured attribute type is what the modeller asserted about the file: its category
// (unsigned, signed, floating point) is taken, with the bit depth the file does declare. A mismatch
// then surfaces in the caller's bit-depth check, which runs in the read itself and so fails the
// item's data (a Data failure) rather than the meta-info of the whole storage (STG-N04, 2026-09-05).
ValueClassID TifImp::GetValueClassFromTiffDataTypeTag(ValueClassID fallbackType)
{
	uint16_t sample_format = 0;
	uint16_t bits_per_sample = 1;   // libtiff's defaults for the two tags below
	uint16_t samples_per_pixel = 1;
	if (!TIFFGetField(m_TiffHandle, TIFFTAG_SAMPLEFORMAT, &sample_format))
	{
		auto fallbackClass = ValueClass::FindByValueClassID(fallbackType);
		if (!fallbackClass || !fallbackClass->IsNumericOrBool())
			return ValueClassID::VT_Unknown;
		bool isFloatingPoint = fallbackClass->IsNumeric() && !fallbackClass->IsIntegral();
		sample_format = isFloatingPoint ? SAMPLEFORMAT_IEEEFP : fallbackClass->IsSigned() ? SAMPLEFORMAT_INT : SAMPLEFORMAT_UINT;
	}

	TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_BITSPERSAMPLE, &bits_per_sample);
	TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_SAMPLESPERPIXEL, &samples_per_pixel);

	UInt32 total_number_of_bits = bits_per_sample * samples_per_pixel;

	switch (sample_format)
	{
	case SAMPLEFORMAT_UINT:
	{
		switch (total_number_of_bits)
		{
		case 1:  return ValueClassID::VT_Bool;
		case 2:  return ValueClassID::VT_UInt2;
		case 4:  return ValueClassID::VT_UInt4;
		case 8:  return ValueClassID::VT_UInt8;
		case 16: return ValueClassID::VT_UInt16;
		case 32: return ValueClassID::VT_UInt32;
		case 64: return ValueClassID::VT_UInt64;
		}
		break;
	}
	case SAMPLEFORMAT_INT:
	{
		switch (total_number_of_bits)
		{
		case 8:  return ValueClassID::VT_Int8;
		case 16: return ValueClassID::VT_Int16;
		case 32: return ValueClassID::VT_Int32;
		case 64: return ValueClassID::VT_Int64;
		}
		break;
	}
	case SAMPLEFORMAT_IEEEFP:
	{
		switch (total_number_of_bits)
		{
		case 32: return ValueClassID::VT_Float32;
		case 64: return ValueClassID::VT_Float64;
		}
		break;
	}
	}

	return ValueClassID::VT_Unknown;
}

void TifImp::GetColor(PALETTE_SIZE index, UByte &r, UByte &g, UByte &b) const
{
	dms_assert(HasColorTable());
	MG_CHECK(index < GetClrImportant()); // index and palette size both come from the file

	//TIFFDirectory *td = &m_TiffHandle->tif_dir;
	dms_assert(m_TiffHandle);

//		td->td_samplesperpixel - td->td_extrasamples == 3
//		uint16_t * td->td_transferfunction[3] ?? 
	uint16_t* rcmap, * gcmap, * bcmap;
	TIFFGetField(m_TiffHandle, TIFFTAG_COLORMAP, &rcmap, &gcmap, &bcmap);
	r = rcmap[index] / 256;
	g = gcmap[index] / 256;
	b = bcmap[index] / 256;
	//r = td->td_colormap[0][index] / 256;
	//g = td->td_colormap[1][index] / 256;
	//b = td->td_colormap[2][index] / 256;
	return;
}

DmsColor TifImp::GetColor(PALETTE_SIZE index) const
{
	dms_assert(HasColorTable());
	MG_CHECK(index < GetClrImportant()); // index and palette size both come from the file

	//TIFFDirectory *td = &m_TiffHandle->tif_dir;
	dms_assert(m_TiffHandle);
	uint16_t* rcmap, * gcmap, * bcmap;
	TIFFGetField(m_TiffHandle, TIFFTAG_COLORMAP, &rcmap, &gcmap, &bcmap);
//		td->td_samplesperpixel - td->td_extrasamples == 3
//		uint16_t * td->td_transferfunction[3] ?? 

	return CombineRGB(
		rcmap[index] / 256,//td->td_colormap[0][index] / 256,
		gcmap[index] / 256,//td->td_colormap[1][index] / 256,
		bcmap[index] / 256 //td->td_colormap[2][index] / 256
	);
}

bool TifImp::SetColorMap(UInt16* red, UInt16* green, UInt16* blue)
{
	return TIFFSetField(m_TiffHandle, TIFFTAG_COLORMAP, red, green, blue);
}

PALETTE_SIZE TifImp::GetClrImportant() const
{
	dms_assert(HasColorTable()); // if case of TrueColor, we should not call this function, PRECONDITION

	return 1 << GetNrBitsPerPixel();
}

// TIFFOpen goes through CreateFileA on Windows, which takes the ANSI code page, while a GeoDMS file name is
// UTF-8: tif reads and writes failed under a Greek or other non-CP1252 path (code audit STG-A19, a sibling of
// #1101, where FilePtrHandle and the bmp storage moved to the wide API). TIFFOpenW takes the wide name, as
// GDAL turns its UTF-8 names into wide ones on Windows.
static TIFF* OpenTiff(WeakStr name, CharPtr mode)
{
	SharedStr fileName = ConvertDmsFileName(name);
#if defined(_WIN32)
	return TIFFOpenW(Utf8_2_wchar(fileName).get(), mode);
#else
	return TIFFOpen(fileName.c_str(), mode);
#endif
}

bool TifImp::OpenForReadDirect(WeakStr name)
{
	m_TiffHandle = OpenTiff(name, "r");
	return m_TiffHandle != nullptr;
}

bool TifImp::OpenForRead(WeakStr name)
{
	if (!OpenForReadDirect(name))
		return false;
	
	// 1 byte false color? Tiled image? 
	//TIFFDirectory *td = &m_TiffHandle->tif_dir;
	if ( (m_TiffHandle == NULL) || (GetNrBitsPerPixel() > MAX_BITS) )
	{
		Close();
		return false;
	}
	m_Mode = TifFileMode::READ;
	return true;
}

bool TifImp::OpenForWriteDirect(WeakStr name)
{
	GetWritePermission(name);

	m_TiffHandle = OpenTiff(name, "w");
	if (m_TiffHandle)
		TIFFSetField(m_TiffHandle, TIFFTAG_SOFTWARE, "GeoDMS"); // no version, so that a file does not differ between builds (#1422)
	return m_TiffHandle;
}

bool TifImp::OpenForWrite(WeakStr name, UInt32 bitsPerSample, UInt32 samplesPerPixel, bool hasPalette, SAMPLEFORMAT sampleFormat)
{
	if (!OpenForWriteDirect(name))
		return false;
	SetDataMode(bitsPerSample, samplesPerPixel, hasPalette, sampleFormat);
	return true;
}

void TifImp::SetBaseFlags(UInt32 bitsPerSample)
{
	//TIFFSetFieldBit(m_TiffHandle, FIELD_TILEDIMENSIONS);
	TIFFSetField   (m_TiffHandle, TIFFTAG_TILEWIDTH,  UInt32(64) );
	TIFFSetField   (m_TiffHandle, TIFFTAG_TILELENGTH, UInt32(64) );

	TIFFSetField(m_TiffHandle, TIFFTAG_COMPRESSION,  COMPRESSION_LZW);
	TIFFSetField(m_TiffHandle, TIFFTAG_ORIENTATION,  ORIENTATION_TOPLEFT);

	TIFFSetField(m_TiffHandle, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG );
	TIFFSetField(m_TiffHandle, TIFFTAG_SUBFILETYPE, 0);

	m_Mode = TifFileMode::WRITE;
}

void TifImp::SetTiled()
{
	//TIFFSetFieldBit(m_TiffHandle, FIELD_TILEDIMENSIONS);
	TIFFSetField   (m_TiffHandle, TIFFTAG_TILEWIDTH,  UInt32(256) );
	TIFFSetField   (m_TiffHandle, TIFFTAG_TILELENGTH, UInt32(256) );
}

void TifImp::SetDataMode(UInt32 bitsPerSample, UInt32 samplesPerPixel, bool hasPalette, SAMPLEFORMAT sampleFormat)
{
	SetBaseFlags(bitsPerSample);

	// TIFF 6.0 allows RGB only for three or more samples per pixel; one sample without a ColorMap is BlackIsZero, as
	// GDAL writes it, which Pillow, WIC and GDI+ open and an RGB image of one sample they refuse (#1422)
	TIFFSetField(m_TiffHandle, TIFFTAG_PHOTOMETRIC
	,	hasPalette ? PHOTOMETRIC_PALETTE
	:	samplesPerPixel >= 3 ? PHOTOMETRIC_RGB
	:	PHOTOMETRIC_MINISBLACK
	);
	TIFFSetField(m_TiffHandle, TIFFTAG_BITSPERSAMPLE, UInt16(bitsPerSample) );
	TIFFSetField(m_TiffHandle, TIFFTAG_SAMPLESPERPIXEL, samplesPerPixel);
	TIFFSetField(m_TiffHandle, TIFFTAG_SAMPLEFORMAT,    sampleFormat.m_Value );

	if (samplesPerPixel > 3)
	{
		unsigned short s = EXTRASAMPLE_ASSOCALPHA;
		TIFFSetField(m_TiffHandle, TIFFTAG_EXTRASAMPLES, 1, &s); // RGB and Alpha
	}
}

void TifImp::WriteStrip(UInt32 row, const void* data, UInt32 size)
{
	TifErrorFrame errFrame;
	tmsize_t result = TIFFWriteEncodedStrip(m_TiffHandle, row, const_cast<void*>(data), size);
	errFrame.ThrowUpWhateverCameUp();
	if (result < 0)
		throwErrorF("tif", "writing strip {} of {} failed", row, TIFFFileName(m_TiffHandle));
}

bool TifImp::ReadNextDir()
{
	return TIFFReadDirectory(m_TiffHandle);
}

bool TifImp::IsTiledTiff() const 
{
	dms_assert(m_TiffHandle);
	return TIFFIsTiled(m_TiffHandle);
} 

void TifImp::SetHeight(UInt32 h)
{
	TIFFSetField(m_TiffHandle, TIFFTAG_IMAGELENGTH, h);
}

void TifImp::SetWidth (UInt32 w)
{
	TIFFSetField(m_TiffHandle, TIFFTAG_IMAGEWIDTH, w);
}

UInt32 TifImp::GetTileWidth() const 
{ 
	dms_assert(m_TiffHandle);
	UInt32 tile_image_width_info = 0;
	if (IsTiledTiff())
		TIFFGetField(m_TiffHandle, TIFFTAG_TILEWIDTH, &tile_image_width_info);
	else
		TIFFGetField(m_TiffHandle, TIFFTAG_IMAGEWIDTH, &tile_image_width_info);
	return tile_image_width_info;
};

SizeT TifImp::GetTileByteWidth() const 
{ 
	dms_assert(m_TiffHandle);
	return IsTiledTiff()
		?	TIFFTileRowSize (m_TiffHandle)
		:	TIFFScanlineSize(m_TiffHandle);
}

UInt32 TifImp::GetTileHeight() const
{ 
	dms_assert(m_TiffHandle);
	UInt32 result = 0;
	if (IsTiledTiff())
		TIFFGetField(m_TiffHandle, TIFFTAG_TILELENGTH, &result); // m_TiffHandle->tif_dir.td_tilelength
	else
	{
		// TIFFGetField leaves its argument untouched when the tag is absent from the file, and
		// RowsPerStrip is optional (single-strip files omit it), so ask for the defaulted value:
		// libtiff's default is 2^32-1, one strip of the full image height.
		UInt32 rps = UInt32(-1), il = 0;
		TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_ROWSPERSTRIP, &rps); // m_TiffHandle->tif_dir.td_rowsperstrip,
		TIFFGetField(m_TiffHandle, TIFFTAG_IMAGELENGTH, &il);  //m_TiffHandle->tif_dir.td_imagelength
		result = Min<UInt32>(rps, il);
	}
	return result;
};

UPoint TifImp::GetTileSize() const
{ 
	return shp2dms_order(
		GetTileWidth(), 
		GetTileHeight()
	);
}
 
SizeT TifImp::GetTileByteSize() const // the # bytes in a row - aligned tile.
{
	return IsTiledTiff() ? TIFFTileSize(m_TiffHandle) : TIFFStripSize(m_TiffHandle);
}


UInt32 TifImp::GetNrBitsPerPixel()  const
{
	dms_assert(m_TiffHandle);
	
	// BitsPerSample, PlanarConfig and SamplesPerPixel are optional tags with TIFF defaults (1,
	// contiguous, 1). TIFFGetField leaves its argument untouched when a tag is absent, which made
	// bilevel, single-band and fax files read uninitialised values here; the defaulted variant
	// answers the TIFF default, and the variables start at those defaults as well.
	UInt16 bps = 1, spp = 1, config = PLANARCONFIG_CONTIG;
	TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_BITSPERSAMPLE, &bps); // m_TiffHandle->tif_dir.td_bitspersample;
	TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_PLANARCONFIG, &config);
	if (config == PLANARCONFIG_CONTIG)			   // m_TiffHandle->tif_dir.td_planarconfig == PLANARCONFIG_CONTIG)
	{
		TIFFGetFieldDefaulted(m_TiffHandle, TIFFTAG_SAMPLESPERPIXEL, &spp);
		bps *= spp;  // m_TiffHandle->tif_dir.td_samplesperpixel;
	}
		
	return bps;
}

void TifImp::UnpackCheck(UInt32 nrDmsBitsPerPixel, UInt32 nrRasterBitsPerPixel, CharPtr functionName, CharPtr direction, CharPtr dataSourceName)
{
	if (nrRasterBitsPerPixel == nrDmsBitsPerPixel)
		return;
	if (nrRasterBitsPerPixel == 8 && nrDmsBitsPerPixel == 1)  // UnpackStrip(BoolPtr ...) can process this
		return;
	if (nrRasterBitsPerPixel == 4 && nrDmsBitsPerPixel == 8)  // UnpackStrip(UInt8* ...) can process this
		return;
	if (nrRasterBitsPerPixel == 24 && nrDmsBitsPerPixel == 32) // UnpackStrip(UInt32* ...) can process this
		return;

	throwErrorF(functionName, "TifImp cannot convert {} bits raster data of {} {} {} bits DMS data"
		, nrRasterBitsPerPixel, dataSourceName, direction, nrDmsBitsPerPixel
	);
}

void TifImp::UnpackStrip(void* stripBuff, Int32 currDataSize, UInt32 nrBitsPerPixel)  const
{
	if (nrBitsPerPixel >= 8)
		return;

	bit_block_t* stripBitsBegin = reinterpret_cast<bit_block_t*>(stripBuff);
	bit_block_t* stripBitsEnd   = stripBitsBegin  + ((currDataSize + sizeof(bit_block_t) - 1) / sizeof(bit_block_t));

	switch (nrBitsPerPixel) {
		case 1: BitSwap(stripBitsBegin, stripBitsEnd); break;
		case 2: TwipSwap(stripBitsBegin, stripBitsEnd); break;
		case 4: NibbleSwap(stripBitsBegin, stripBitsEnd); break;
	}
}

//  --FUNCS ------------------------------------------------------------------
void TifImp::UnpackStrip(UInt32* pixelData, void* stripBuff, UInt32 nrBitsPerPixel, Int32& currNrProcesedBytes, UInt32 nrBytesPerRow, UInt32 tw, UInt32 th, UInt32 tw_aligned, UInt32 defaultColor)  const
{
	if (nrBitsPerPixel == 24) // expand to 32 bit values
	{
		assert(stripBuff == (void*)pixelData); // expand to 4 byte values
		UInt32 tw3 = tw * 3, tw4 = tw * 4;
		assert(nrBytesPerRow >= tw3);
		assert(nrBytesPerRow <= tw4);

		currNrProcesedBytes = 4 * ((currNrProcesedBytes + 2) / 3);

		UInt8*    pixelDataBegin = reinterpret_cast<UInt8   *>(pixelData) + SizeT(th)*nrBytesPerRow;
		DmsColor* colorDataBegin = reinterpret_cast<DmsColor*>(pixelData) + SizeT(th)*tw;
		for (; th; --th)
		{
			pixelDataBegin -= nrBytesPerRow;
			UInt8*    pixelDataEnd = pixelDataBegin + tw3;
			DmsColor* colorDataEnd = colorDataBegin; colorDataBegin -= tw;

			assert(reinterpret_cast<UInt8*>(colorDataBegin) >= pixelDataBegin);

			while (colorDataEnd != colorDataBegin)
			{
				pixelDataEnd -= 3;
				*--colorDataEnd = CombineRGB(pixelDataEnd[0], pixelDataEnd[1], pixelDataEnd[2]);
			}
			assert(pixelDataEnd == pixelDataBegin);
		}
		assert(reinterpret_cast<UInt8*>(colorDataBegin) == pixelDataBegin);
	}
	else if (nrBitsPerPixel == 32)
	{
		uint16_t sampleFormat;
		if (!TIFFGetField(m_TiffHandle, TIFFTAG_SAMPLEFORMAT, &sampleFormat))
			return;
		if (sampleFormat == SAMPLEFORMAT_UINT)
		{
			if (defaultColor != UNDEFINED_VALUE(UInt32))
			{
				auto nrValues = currNrProcesedBytes / 4;
				while (nrValues--)
				{
					if (*pixelData == UNDEFINED_VALUE(UInt32))
						*pixelData = defaultColor;
					++pixelData;
				}
			}
		}
		if (sampleFormat == SAMPLEFORMAT_INT)
		{
			if (defaultColor != UInt32(UNDEFINED_VALUE(Int32)))
			{
				auto nrValues = currNrProcesedBytes / 4;
				while (nrValues--)
				{
					if (*pixelData == UInt32(UNDEFINED_VALUE(Int32)))
						*pixelData = defaultColor;
					++pixelData;
				}
			}
		}
	}
}

void TifImp::UnpackStrip(UInt8* pixelData, void* stripBuff, UInt32 nrBitsPerPixel, Int32& currNrProcesedBytes, UInt32 nrBytesPerRow, UInt32 tw, UInt32 th, UInt32 tw_aligned, UInt8 defaultColor)  const
{
	if (nrBitsPerPixel == 4)
	{
		MG_CHECK(nrBytesPerRow * 2 >= tw); // strip geometry from the file's tags

		// the read rows, expanded to a byte per pixel; doubling the bytes counted the padding nibble of an odd width
		currNrProcesedBytes = ((currNrProcesedBytes + nrBytesPerRow - 1) / nrBytesPerRow) * tw;

		// UnpackStrip(void*) has swapped the nibbles of each byte already, so the first pixel of a byte, which
		// TIFF puts in its high nibble, is in its low nibble here. This expansion took the high nibble first,
		// and read every pair of pixels in reverse and the last pixel of an odd row as its padding (STG-A12).
		while (th)
		{
			--th;
			UInt8* pixelDataBegin = pixelData + SizeT(th)*nrBytesPerRow;
			UInt8* pixelDataEnd = pixelDataBegin + nrBytesPerRow;
			UInt8* byteDataBegin = pixelData + SizeT(th)*tw;
			UInt8* byteDataEnd = byteDataBegin + tw;
			if (tw % 2)
				*--byteDataEnd = (*--pixelDataEnd) & 0x0F;
			MG_CHECK(byteDataBegin >= pixelDataBegin);
			MG_CHECK((byteDataEnd - byteDataBegin) % 2 == 0);

			// byte by byte: a row starts at an odd address when the tile width is odd, where a UInt16 cannot be stored
			while (byteDataEnd != byteDataBegin)
			{
				UInt8 pixelPair = *--pixelDataEnd;
				*--byteDataEnd = pixelPair >> 4;
				*--byteDataEnd = pixelPair & 0x0F;
			}
			dms_assert(pixelDataEnd == pixelDataBegin);
		}
	}
}


// libtiff reports an error to the handler, which records it only into the innermost TifErrorFrame, and
// there was none here (only Open and Close had one): a tile or strip that failed to decode was read as
// the default colour, a corrupt TIFF as nodata without a message, and a failed write went unnoticed.
// The gdal.grid twin throws on both.
SizeT TifImp::ReadTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y, UInt32 strip_y, SizeT tileByteSize) const
{
	TifErrorFrame errFrame;
	tmsize_t result = IsTiledTiff()
		? TIFFReadTile(m_TiffHandle, stripBuff, tile_x, tile_y, 0, 0)
		: TIFFReadEncodedStrip(m_TiffHandle, strip_y, stripBuff, tileByteSize);
	errFrame.ThrowUpWhateverCameUp();
	if (result < 0)
		throwErrorF("tif", "reading the tile at ({}, {}) of {} failed", tile_x, tile_y, TIFFFileName(m_TiffHandle));
	return result;
}

SizeT TifImp::WriteTile(void* stripBuff, UInt32 tile_x, UInt32 tile_y)
{
	TifErrorFrame errFrame;
	tmsize_t result = TIFFWriteTile(m_TiffHandle, stripBuff, tile_x, tile_y, 0, 0);
	errFrame.ThrowUpWhateverCameUp();
	if (result < 0)
		throwErrorF("tif", "writing the tile at ({}, {}) of {} failed", tile_x, tile_y, TIFFFileName(m_TiffHandle));
	return result;
}

