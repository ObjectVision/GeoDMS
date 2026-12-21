# Geo - Geometry operators library
file(GLOB_RECURSE GEO_SOURCES CONFIGURE_DEPENDS src/*.cpp)
file(GLOB_RECURSE GEO_HEADERS CONFIGURE_DEPENDS src/*.h)

add_library(DmGeo SHARED ${GEO_SOURCES} ${GEO_HEADERS})
target_precompile_headers(DmGeo PRIVATE src/GeoPCH.h)

target_include_directories(DmGeo
    PUBLIC  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# GEO_EXPORTS is defined by the DLL's PCH (src/GeoPCH.h). Defining it here as well
# caused C4005 (macro redefinition) in every TU; the .vcxproj relies on the PCH alone.

find_package(FFTW3 CONFIG)
find_package(FFTW3f CONFIG) # single-precision fftwf_ API, used by the Fft32 potential backends
find_package(CGAL CONFIG)
find_package(GEOS CONFIG)
find_package(GDAL)
find_package(PROJ CONFIG)

target_link_libraries(DmGeo PUBLIC DmRtc DmStx DmStg DmClc)
if(FFTW3_FOUND AND FFTW3f_FOUND)
    target_link_libraries(DmGeo PRIVATE FFTW3::fftw3 FFTW3::fftw3f)
else()
    # Exclude FFTW3-dependent sources when FFTW3 is not available
    list(FILTER GEO_SOURCES EXCLUDE REGEX "(Potential|OperPot)\\.cpp$")
    set_property(TARGET DmGeo PROPERTY SOURCES ${GEO_SOURCES} ${GEO_HEADERS})
endif()
if(CGAL_FOUND)
    target_link_libraries(DmGeo PRIVATE CGAL::CGAL)
    if(MSVC)
        # With MSVC, CGAL::CGAL passes /fp:strict and /fp:except- to every source that links it, for the
        # interval arithmetic of its exact predicates. Under /fp:strict std::max is not compiled into maxss,
        # which made the inner loop of proximity in Potential.cpp 1.8 to 2.7 times as slow as in the msbuild
        # build (#1448). So only the sources that include a CGAL header, directly or through
        # BoostGeometryImpl.h or CGAL_Traits.h, get those options; they skip the precompiled header, which is
        # built with the /fp:precise of the rest of DmGeo.
        get_target_property(_cgal_target CGAL::CGAL ALIASED_TARGET)
        if(NOT _cgal_target)
            set(_cgal_target CGAL::CGAL)
        endif()
        get_target_property(_cgal_options ${_cgal_target} INTERFACE_COMPILE_OPTIONS)
        if(_cgal_options)
            list(FILTER _cgal_options EXCLUDE REGEX "/fp:")
            set_target_properties(${_cgal_target} PROPERTIES INTERFACE_COMPILE_OPTIONS "${_cgal_options}")
        endif()
        set(_cgal_sources
            src/BoostGeometry.cpp src/BoostGeometry_bp.cpp src/BoostGeometry_cgal.cpp src/BoostGeometry_dms.cpp
            src/BoostGeometry_geos.cpp src/BoostPolygon.cpp src/CGAL.cpp src/Voronoi.cpp src/WindingOrder.cpp)
        set_source_files_properties(${_cgal_sources} PROPERTIES
            COMPILE_OPTIONS "/fp:strict;/fp:except-"
            SKIP_PRECOMPILE_HEADERS ON)
    endif()
endif()
if(GEOS_FOUND)
    target_link_libraries(DmGeo PRIVATE GEOS::geos)
endif()
if(GDAL_FOUND)
    # GDAL's headers only: DmGeo calls GDAL through the functions of DmStg in gdal/gdal_base.h,
    # because DmStg holds the engine's only GDAL (#1381). Linking GDAL here as well gave DmGeo
    # a second, nearly complete copy of the static GDAL on Linux.
    target_include_directories(DmGeo SYSTEM PRIVATE $<TARGET_PROPERTY:GDAL::GDAL,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
if(PROJ_FOUND)
    target_link_libraries(DmGeo PRIVATE PROJ::proj)
endif()
