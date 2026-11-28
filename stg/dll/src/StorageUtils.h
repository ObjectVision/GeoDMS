// Copyright (C) 1998-2026 Object Vision B.V.
// License: GNU GPL 3
/////////////////////////////////////////////

#if defined(_MSC_VER)
#pragma once
#endif

/*
 *  Free-function helpers shared by the storage managers: stream-type
 *  determination for data items, table-domain lookup and attribute matching,
 *  projection reference/base resolution, and grid georeferencing (the affine
 *  transformation of a grid data item, reading/writing GeoRef files, and the
 *  check that a grid to be written as a raster has cells).
 */

#if !defined(__STG_STORAGEUTILS_H)
#define __STG_STORAGEUTILS_H

#include "StgBase.h"
#include "FileResult.h"

// ------------------------------------------------------------------------
//
// Helper functions
//
// ------------------------------------------------------------------------

const ValueClass* GetStreamType(const AbstrDataObject* adi);
const ValueClass* GetStreamType(const AbstrDataItem* adi);

const AbstrUnit*  StorageHolder_GetTableDomain(const TreeItem* storageHolder);
bool              TableDomain_IsAttr(const AbstrUnit* domain, const AbstrDataItem* adi);

SharedUnit FindProjectionRef (const TreeItem* storageHolder, const AbstrUnit* uDomain);
SharedUnit FindProjectionBase(const TreeItem* storageHolder, const AbstrUnit* uDomain);

// a raster file has at least one row and one column: throws, naming writtenItem and fileName, when gridDomain has no
// elements. A raster writer calls it before it makes anything of the file, its world file included, and before it
// takes the width and height of the range of gridDomain, which for an empty range do not fit in an Int32 (#1387)
void CheckRasterHasCells(const TreeItem* writtenItem, const AbstrUnit* gridDomain, CharPtr fileName);

auto GetAffineTransformationFromGridDataItem(const AbstrDataItem* grid_adi, bool offset_to_top_left_cell=true)->Transformation<Float64>;
FileResult WriteGeoRefFile(const AbstrDataItem* diGrid, WeakStr geoRefFileName);
// gives uDomain the projection on uBase that the world file geoRefFileName describes (.tfw, .bmpw); a missing file is an error
void ReadGeoRefFile(WeakStr geoRefFileName, AbstrUnit* uDomain, const AbstrUnit* uBase);


#endif // __STG_STORAGEUTILS_H
