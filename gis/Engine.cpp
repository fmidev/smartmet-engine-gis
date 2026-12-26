#include "Engine.h"
#include "Config.h"
#include "GdalUtils.h"
#include "MapOptions.h"
#include "Normalize.h"
#include <boost/algorithm/string/join.hpp>
#include <fmt/format.h>
#include <gis/BBox.h>
#include <gis/Box.h>
#include <gis/CoordinateMatrixCache.h>
#include <gis/CoordinateTransformation.h>
#include <gis/EPSGInfo.h>
#include <gis/GdalRegister.h>
#include <gis/GeometryAmalgamator.h>
#include <gis/GeometrySimplifier.h>
#include <gis/Host.h>
#include <gis/OGR.h>
#include <gis/PostGIS.h>
#include <macgyver/Cancellation.h>
#include <macgyver/DateTime.h>
#include <macgyver/Exception.h>
#include <macgyver/Hash.h>
#include <macgyver/StringConversion.h>
#include <spine/Reactor.h>
#include <array>
#include <chrono>
#include <cctype>
#include <cpl_error.h>
#include <ctime>
#include <geos_c.h>
#include <iostream>
#include <map>
#include <memory>
#include <ogrsf_frmts.h>
#include <optional>
#include <set>
#include <utility>
#include <variant>
#include <vector>

namespace SmartMet::Spine
{
class CRSRegistry;
}  // namespace SmartMet::Spine
struct tm;

const auto featuredeleter = [](OGRFeature* p) { OGRFeature::DestroyFeature(p); };
using SafeFeature = std::unique_ptr<OGRFeature, decltype(featuredeleter)>;

namespace SmartMet
{
namespace Engine
{
namespace Gis
{
namespace
{
// GDAL reports the reason for most failures through the CPL error state instead
// of the return value. This returns the pending message as a suffix for an
// exception message, ": <message>", or an empty string if GDAL has reported
// nothing since the last CPLErrorReset().
std::string gdal_error_suffix()
{
  const char* msg = CPLGetLastErrorMsg();
  if (msg == nullptr || *msg == '\0')
    return {};
  return std::string(": ") + msg;
}

// ----------------------------------------------------------------------
/*!
 * \brief Validate a SQL identifier (schema, table or column name)
 *
 * Several code paths below build PostGIS queries by string concatenation
 * (ExecuteSQL), or pass a "schema.table" string to GDAL's PG driver. The
 * schema, table and column names can originate from request-substitutable
 * WMS product templates, so they MUST be validated before being placed in
 * an SQL context, otherwise they enable SQL injection.
 *
 * We accept only the classic unquoted-identifier syntax: a letter or
 * underscore followed by letters, digits or underscores. Such a string
 * cannot contain quotes, whitespace, dots, semicolons, parentheses or
 * comment markers and therefore cannot break out of the identifier
 * context.
 */
// ----------------------------------------------------------------------

bool is_valid_identifier(const std::string& name)
{
  if (name.empty())
    return false;
  const auto first = static_cast<unsigned char>(name.front());
  if (std::isalpha(first) == 0 && first != '_')
    return false;
  for (char c : name)
  {
    const auto uc = static_cast<unsigned char>(c);
    if (std::isalnum(uc) == 0 && c != '_')
      return false;
  }
  return true;
}

void validate_identifier(const std::string& name, const char* what)
{
  if (!is_valid_identifier(name))
    throw Fmi::Exception(BCP,
                         fmt::format("Gis-engine: invalid {} '{}': only SQL identifiers matching "
                                     "[A-Za-z_][A-Za-z0-9_]* are accepted",
                                     what,
                                     name));
}

// Quote an already-validated identifier as a PostgreSQL identifier. This is
// defense in depth on top of validate_identifier(): it neutralizes reserved
// words and mixed case, and doubles any embedded double quote even though
// validation forbids one from ever reaching here.
std::string quote_identifier(const std::string& name)
{
  std::string quoted = "\"";
  for (char c : name)
  {
    if (c == '"')
      quoted += "\"\"";
    else
      quoted += c;
  }
  quoted += '"';
  return quoted;
}

int getEpsgCode(const GDALDataPtr& connection,
                const std::string& schema,
                const std::string& table,
                const std::string& geometry_column,
                const SmartMet::Engine::Gis::Config& config)
{
  try
  {
    auto layerdeleter = [&](OGRLayer* p) { connection->ReleaseResultSet(p); };
    using SafeLayer = std::unique_ptr<OGRLayer, decltype(layerdeleter)>;

    validate_identifier(schema, "schema name");
    validate_identifier(table, "table name");
    validate_identifier(geometry_column, "geometry column name");

    std::string sqlStmt = fmt::format("select st_srid({}) from {}.{} limit 1;",
                                      quote_identifier(geometry_column),
                                      quote_identifier(schema),
                                      quote_identifier(table));

    CPLErrorReset();
    SafeLayer pLayer(connection->ExecuteSQL(sqlStmt.c_str(), nullptr, nullptr), layerdeleter);

    if (!pLayer)
      throw Fmi::Exception(
          BCP,
          "Gis-engine: PostGIS metadata query failed: '" + sqlStmt + "'" + gdal_error_suffix());

    SafeFeature pFeature(pLayer->GetNextFeature(), featuredeleter);

    // The SRID is zero if the geometry has none, and the field is null for a null geometry
    int epsg = 0;
    if (pFeature)
      epsg = pFeature->GetFieldAsInteger(0);

    if (epsg > 0)
      return epsg;

    auto default_epsg = config.getDefaultEPSG();

    if (default_epsg)
    {
      if (!config.quiet())
        std::cerr << "Warning: sqlStmt returned no SRID. Setting EPSG to default value "
                  << *default_epsg << '\n';
      return *default_epsg;
    }

    if (pFeature)
      throw Fmi::Exception(BCP, "Gis-engine: No SRID received from " + sqlStmt);

    throw Fmi::Exception(BCP, "Gis-engine: Null feature received from " + sqlStmt);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

GDALDataPtr db_connection(const Config& config, const std::string& pgname)
{
  try
  {
    // Read it from the database
    const postgis_connection_info& pgci = config.getPostGISConnectionInfo(pgname);

    Fmi::Host host(pgci.host, pgci.database, pgci.username, pgci.password, pgci.port);

    return host.connect();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// Apply the per-geometry simplification pipeline (minarea / mindistance /
// new simplifier). The amalgamator is intentionally skipped for the per-feature
// path: amalgamation merges separate polygons into one and would discard the
// per-feature attribute association used by getFeatures().
Fmi::Features simplify(const Fmi::Features& theFeatures, const MapOptions& theOptions)
{
  Fmi::Features newfeatures;
  const bool no_simplification =
      !theOptions.minarea && !theOptions.mindistance && !theOptions.simplifier.active();

  for (const auto& feature : theFeatures)
  {
    if (no_simplification)
    {
      newfeatures.push_back(feature);
      continue;
    }

    auto newfeature = std::make_shared<Fmi::Feature>(*feature);

    // A feature has no geometry if the database has none or it could not be projected
    if (theOptions.minarea && newfeature->geom)
      newfeature->geom.reset(Fmi::OGR::despeckle(*(feature->geom), *theOptions.minarea));

    if (theOptions.mindistance && newfeature->geom)
    {
      const double kilometers_to_degrees = 1.0 / 110.0;  // one degree latitude =~ 110 km
      const double kilometers_to_meters = 1000;

      const auto* crs = newfeature->geom->getSpatialReference();
      bool geographic = (crs ? crs->IsGeographic() : false);

      if (!geographic)
        newfeature->geom.reset(newfeature->geom->SimplifyPreserveTopology(
            kilometers_to_meters * (*theOptions.mindistance)));
      else
        newfeature->geom.reset(newfeature->geom->SimplifyPreserveTopology(
            kilometers_to_degrees * (*theOptions.mindistance)));
    }

    if (newfeature->geom)
    {
      std::vector<OGRGeometryPtr> wrap{newfeature->geom};
      theOptions.simplifier.apply(wrap, false);
      newfeature->geom = wrap.front();
      if (newfeature->geom)
        newfeatures.push_back(newfeature);
    }
  }
  return newfeatures;
}

// ----------------------------------------------------------------------
/*!
 * \brief Create cache-keys for the map options
 */
// ----------------------------------------------------------------------

std::pair<std::string, std::string> cache_keys(const MapOptions& theOptions,
                                               const Fmi::SpatialReference* theSR)
{
  try
  {
    std::string wkt = "NULL";
    if (theSR)
      wkt = Fmi::OGR::exportToWkt(*theSR);

    // The database must be in the key: the same table may exist in several of them
    std::string basic = theOptions.pgname;
    basic += '|';
    basic += theOptions.schema;
    basic += '|';
    basic += theOptions.table;
    basic += '|';
    basic += boost::algorithm::join(theOptions.fieldnames, "|");
    basic += '|';
    basic += (theOptions.where ? *theOptions.where : "");
    basic += '|';
    basic += wkt;

    std::string key = basic;
    key += '|';
    key += Fmi::to_string(theOptions.minarea ? *theOptions.minarea : 0.0);
    key += '|';
    key += Fmi::to_string(theOptions.mindistance ? *theOptions.mindistance : 0.0);
    key += '|';
    key += Fmi::to_string(theOptions.amalgamator.hash_value());
    key += '|';
    key += Fmi::to_string(theOptions.simplifier.hash_value());
    key += "|cov=";
    key += (theOptions.coverage ? Fmi::to_string(*theOptions.coverage) : std::string("none"));

    return std::make_pair(basic, key);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Read a date-time field as GDAL returns it, returns false on failure
 */
// ----------------------------------------------------------------------

bool get_field_time(OGRFeature& feature, int field, tm& t)
{
  return feature.GetFieldAsDateTime(
      field, &t.tm_year, &t.tm_mon, &t.tm_mday, &t.tm_hour, &t.tm_min, &t.tm_sec, &t.tm_isdst);
}

// ----------------------------------------------------------------------
/*!
 * \brief Convert a date-time read by GDAL to a time
 */
// ----------------------------------------------------------------------

Fmi::DateTime field_time(tm t)
{
  t.tm_year -= 1900;  // years after 1900
  t.tm_mon -= 1;      // months 0..11
  return Fmi::DateTime::from_tm(t);
}

// ----------------------------------------------------------------------
/*!
 * \brief List all available times of the table
 */
// ----------------------------------------------------------------------

void read_timesteps(const GDALDataPtr& connection,
                    const MetaDataQueryOptions& theOptions,
                    MetaData& metadata)
{
  auto layerdeleter = [&](OGRLayer* p) { connection->ReleaseResultSet(p); };
  using SafeLayer = std::unique_ptr<OGRLayer, decltype(layerdeleter)>;

  std::string sqlStmt =
      fmt::format("SELECT DISTINCT({0}) FROM {1}.{2} WHERE {0} IS NOT NULL ORDER by {0}",
                  quote_identifier(*theOptions.time_column),
                  quote_identifier(theOptions.schema),
                  quote_identifier(theOptions.table));

  CPLErrorReset();
  SafeLayer pLayer(connection->ExecuteSQL(sqlStmt.c_str(), nullptr, nullptr), layerdeleter);

  if (!pLayer)
    throw Fmi::Exception(
        BCP, "Gis-engine: PostGIS metadata query failed: '" + sqlStmt + "'" + gdal_error_suffix());

  while (true)
  {
    SafeFeature pFeature(pLayer->GetNextFeature(), featuredeleter);
    if (!pFeature)
      break;

    tm timeinfo{};

    bool ret = get_field_time(*pFeature, 0, timeinfo);

    if (!ret)
    {
      std::cout << "Reading values from '" << theOptions.schema << "." << theOptions.table << "."
                << *theOptions.time_column << "' failed!\n";
      break;
    }

    metadata.timesteps.push_back(field_time(timeinfo));
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Establish starttime and endtime of the table
 */
// ----------------------------------------------------------------------

void read_time_interval(const GDALDataPtr& connection,
                        const MetaDataQueryOptions& theOptions,
                        const Fmi::TimeDuration& timestep,
                        MetaData& metadata)
{
  auto layerdeleter = [&](OGRLayer* p) { connection->ReleaseResultSet(p); };
  using SafeLayer = std::unique_ptr<OGRLayer, decltype(layerdeleter)>;

  std::string sqlStmt = fmt::format(
      "SELECT min({0}) as mintime, max({0}) as maxtime FROM {1}.{2} WHERE {0} IS NOT NULL",
      quote_identifier(*theOptions.time_column),
      quote_identifier(theOptions.schema),
      quote_identifier(theOptions.table));

  CPLErrorReset();
  SafeLayer pLayer(connection->ExecuteSQL(sqlStmt.c_str(), nullptr, nullptr), layerdeleter);

  if (!pLayer)
    throw Fmi::Exception(
        BCP, "Gis-engine: PostGIS metadata query failed: '" + sqlStmt + "'" + gdal_error_suffix());

  SafeFeature pFeature(pLayer->GetNextFeature(), featuredeleter);

  if (!pFeature)
    throw Fmi::Exception(
        BCP, "Gis-engine: PostGIS feature query failed: '" + sqlStmt + "'" + gdal_error_suffix());

  tm start_tm{};
  tm end_tm{};

  bool ret1 = get_field_time(*pFeature, 0, start_tm);
  bool ret2 = get_field_time(*pFeature, 1, end_tm);

  if (!ret1 || !ret2)
  {
    std::cout << "Reading values from '" << theOptions.schema << "." << theOptions.table << "."
              << *theOptions.time_column << "' failed!\n";
  }
  else
  {
    auto starttime = field_time(start_tm);
    auto endtime = field_time(end_tm);
    metadata.timeinterval = TimeInterval{starttime, endtime, timestep};
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Test whether a geometry with the same name and type has already been handled
 *
 * Geometries with the same name and type from the same table are merged, except
 * for points. Geometries from different tables are not merged. Registers the
 * geometry as seen on first encounter.
 */
// ----------------------------------------------------------------------

bool is_handled_geometry(std::map<std::string, std::string>& geomid_pgkey_map,
                         const std::string& geomName,
                         OGRwkbGeometryType geomType,
                         const std::string& pgKey)
{
  std::string geom_id = (geomName + Fmi::to_string(static_cast<int>(geomType)));
  auto pos = geomid_pgkey_map.find(geom_id);
  if (pos == geomid_pgkey_map.end())
  {
    // Geometry (name+type) encountered first time
    geomid_pgkey_map[geom_id] = pgKey;
    return false;
  }

  // Geom of the same type and source_name processed already
  if (pos->second != pgKey)
    return true;

  // Skip POINT-geometry with the same name and type. For example city 'Brest' can be
  // found both in France and in Belarus. Other than POINT-geometries are
  // merged, for example roads are stored in small sections and must be merged
  return (geomType == wkbPoint);
}

// ----------------------------------------------------------------------
/*!
 * \brief Merge a new geometry into a previous one with the same name and type
 */
// ----------------------------------------------------------------------

void merge_geometry(std::shared_ptr<OGRGeometry>& previousGeom,
                    const OGRGeometry* geom,
                    OGRwkbGeometryType geomType)
{
  if (geomType == wkbMultiLineString)
  {
    // Multilinestrings are merged with addGeometryDirectly-function
    auto* geom_tmp = dynamic_cast<OGRMultiLineString*>(previousGeom->clone());
    const auto* new_geom = dynamic_cast<const OGRMultiLineString*>(geom);
    // Iterate the LINESTRINGS inside Multilinestring and add them to old one
    for (int i = 0; i < new_geom->getNumGeometries(); i++)
    {
      geom_tmp->addGeometryDirectly(new_geom->getGeometryRef(i)->clone());
    }
    previousGeom.reset(geom_tmp);
  }
  else
  {
    // For other geometries use Union-function
    previousGeom.reset(previousGeom->Union(geom));
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Add a geometry to the geometries of the same type, merging it with a namesake
 */
// ----------------------------------------------------------------------

void add_geometry(std::map<int, NameOGRGeometryMap>& geometries,
                  const std::string& geomName,
                  OGRwkbGeometryType geomType,
                  const OGRGeometry* geom)
{
  // If same name and type found
  if (geometries.find(geomType) == geometries.end())
  {
    // If that type of geometries not found, add new one
    NameOGRGeometryMap nameOGRGeometryMap;
    nameOGRGeometryMap.insert(make_pair(geomName, std::shared_ptr<OGRGeometry>(geom->clone())));
    geometries.insert(std::make_pair(geomType, nameOGRGeometryMap));
    return;
  }

  // That type of geometries found
  NameOGRGeometryMap& nameOGRGeometryMap = geometries[geomType];
  // If named area not found, add new one
  if (nameOGRGeometryMap.find(geomName) == nameOGRGeometryMap.end())
  {
    nameOGRGeometryMap.insert(
        std::make_pair(geomName, std::shared_ptr<OGRGeometry>(geom->clone())));
  }
  else
  {
    // Do the merge with the new and old one
    merge_geometry(nameOGRGeometryMap[geomName], geom, geomType);
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Amalgamate nearby polygons of a geometry
 */
// ----------------------------------------------------------------------

OGRGeometryPtr amalgamate(OGRGeometryPtr geom, const MapOptions& theOptions)
{
  std::vector<OGRGeometryPtr> wrap{geom};
  // Pass minarea to the amalgamator as a per-cluster total-area filter:
  // any cluster whose summed polygon area is below this km^2 threshold
  // cannot possibly produce a merged outline that survives the downstream
  // minarea despeckle, so the amalgamator may skip its CDT entirely.
  // Working on a local copy keeps theOptions logically const.
  auto amalg = theOptions.amalgamator;
  if (theOptions.minarea)
    amalg.minTotalArea(*theOptions.minarea);
  amalg.apply(wrap);
  // The amalgamator may explode a single MultiPolygon into multiple
  // polygons; re-pack into a single geometry so downstream code is
  // unchanged. The original CRS is preserved by cloning.
  const auto* sr = geom->getSpatialReference();
  if (wrap.empty())
  {
    geom.reset();
  }
  else if (wrap.size() == 1)
  {
    geom = wrap.front();
    if (geom && sr)
      geom->assignSpatialReference(sr);
  }
  else
  {
    auto* mp = new OGRMultiPolygon();
    if (sr)
      mp->assignSpatialReference(sr);
    for (const auto& g : wrap)
      if (g && !g->IsEmpty())
        mp->addGeometryDirectly(g->clone());
    geom.reset(mp);
  }
  return geom;
}

// ----------------------------------------------------------------------
/*!
 * \brief Simplify a geometry preserving topology with a tolerance given in kilometers
 */
// ----------------------------------------------------------------------

void simplify_by_distance(OGRGeometryPtr& geom, double theDistance)
{
  const double kilometers_to_degrees = 1.0 / 110.0;  // one degree latitude =~ 110 km
  const double kilometers_to_meters = 1000;

  const auto* crs = geom->getSpatialReference();
  bool geographic = (crs ? crs->IsGeographic() : false);
  if (!geographic)
    geom.reset(geom->SimplifyPreserveTopology(kilometers_to_meters * theDistance));
  else
    geom.reset(geom->SimplifyPreserveTopology(kilometers_to_degrees * theDistance));
}

// ----------------------------------------------------------------------
/*!
 * \brief Apply the simplification pipeline to a geometry
 *
 * Order:
 *   1) amalgamator (merges nearby polygons via constrained Delaunay)
 *   2) minarea  (despeckle isolated polygons by km^2)
 *   3) mindistance (GEOS SimplifyPreserveTopology in km)
 *   4) simplifier (Douglas-Peucker / Visvalingam-Whyatt, pixel-based)
 */
// ----------------------------------------------------------------------

// ----------------------------------------------------------------------
/*!
 * \brief Simplify the polygons of a geometry together as a coverage
 *
 * GEOS CoverageSimplifyVW keeps the shared edges of neighbouring polygons identical, so heavy
 * simplification leaves no gaps or overlaps between them. An input that is not a valid coverage
 * is simplified anyway, with one warning naming the query.
 */
// ----------------------------------------------------------------------

OGRGeometryPtr simplify_coverage(const OGRGeometryPtr& geom,
                                 double theTolerance,
                                 const MapOptions& theOptions)
{
  if (!geom || geom->IsEmpty())
    return geom;

  GEOSContextHandle_t ctx = OGRGeometry::createGEOSContext();
  GEOSGeom input = geom->exportToGEOS(ctx);
  if (!input)
  {
    OGRGeometry::freeGEOSContext(ctx);
    throw Fmi::Exception(BCP, "Failed to convert the shape to GEOS for coverage simplification");
  }

  if (GEOSCoverageIsValid_r(ctx, input, 0, nullptr) != 1)
    std::cerr << "Warning: the shape " << theOptions.schema << '.' << theOptions.table
              << (theOptions.where ? " where " + *theOptions.where : std::string())
              << " is not a valid coverage; simplified anyway\n";

  GEOSGeom output = GEOSCoverageSimplifyVW_r(ctx, input, theTolerance, 0);
  GEOSGeom_destroy_r(ctx, input);
  if (!output)
  {
    OGRGeometry::freeGEOSContext(ctx);
    throw Fmi::Exception(BCP, "GEOS coverage simplification failed");
  }

  OGRGeometryPtr result(OGRGeometryFactory::createFromGEOS(ctx, output));
  GEOSGeom_destroy_r(ctx, output);
  OGRGeometry::freeGEOSContext(ctx);
  if (!result)
    throw Fmi::Exception(BCP, "Failed to convert the coverage simplification result from GEOS");

  if (const auto* sr = geom->getSpatialReference())
    result->assignSpatialReference(sr);
  return result;
}

OGRGeometryPtr apply_simplification_pipeline(OGRGeometryPtr geom, const MapOptions& theOptions)
{
  if (geom)
    geom = amalgamate(geom, theOptions);

  if (theOptions.minarea && geom)
    geom.reset(Fmi::OGR::despeckle(*geom, *theOptions.minarea));

  if (theOptions.mindistance && geom)
    simplify_by_distance(geom, *theOptions.mindistance);

  // A coverage is simplified as a whole instead of polygon by polygon
  if (theOptions.coverage && geom)
    return simplify_coverage(geom, *theOptions.coverage, theOptions);

  if (geom)
  {
    std::vector<OGRGeometryPtr> wrap{geom};
    theOptions.simplifier.apply(wrap, false);
    geom = wrap.empty() ? OGRGeometryPtr() : wrap.front();
  }

  return geom;
}

// Add quotation mark in the beginning and in the end of nonempty SVG strings
void quote_svg_strings(std::map<std::string, std::string>& theSvgs)
{
  for (auto& svg : theSvgs)
  {
    if (!svg.second.empty() && svg.second[0] != '"')
    {
      svg.second.insert(0, "\"");
      svg.second.append("\"");
    }
  }
}

}  // namespace

OGREnvelope Engine::getTableEnvelope(const GDALDataPtr& connection,
                                     const std::string& schema,
                                     const std::string& table,
                                     const std::string& geometry_column,
                                     bool quiet) const
{
  try
  {
    // we assume there is just one geometry column
    auto fixed_bbox = itsConfig->getTableBBox(schema, table);
    if (fixed_bbox)
    {
      OGREnvelope bbox;
      bbox.MinX = fixed_bbox->west;
      bbox.MinY = fixed_bbox->south;
      bbox.MaxX = fixed_bbox->east;
      bbox.MaxY = fixed_bbox->north;
      return bbox;
    }

    validate_identifier(schema, "schema name");
    validate_identifier(table, "table name");
    validate_identifier(geometry_column, "geometry column name");

#if 0
    std::string sqlStmt = "SELECT ST_EstimatedExtent('" + schema + "', '" + table + "', '" +
                          geometry_column + "')::geometry as extent";
#else
    std::string sqlStmt = fmt::format("SELECT ST_Extent({})::geometry as extent FROM {}.{}",
                                      quote_identifier(geometry_column),
                                      quote_identifier(schema),
                                      quote_identifier(table));
#endif

    auto layerdeleter = [&](OGRLayer* p) { connection->ReleaseResultSet(p); };
    using SafeLayer = std::unique_ptr<OGRLayer, decltype(layerdeleter)>;

    CPLErrorReset();
    SafeLayer pLayer(connection->ExecuteSQL(sqlStmt.c_str(), nullptr, nullptr), layerdeleter);

    if (!pLayer)
      throw Fmi::Exception(
          BCP,
          "Gis-engine: PostGIS metadata query failed: '" + sqlStmt + "'" + gdal_error_suffix());

    SafeFeature pFeature(pLayer->GetNextFeature(), featuredeleter);

    if (!pFeature)
      throw Fmi::Exception(
          BCP, "Gis-engine: PostGIS feature query failed: '" + sqlStmt + "'" + gdal_error_suffix());

    // get geometry
    OGRGeometry* pGeometry = pFeature->GetGeometryRef();

    if (!pGeometry)
    {
      Fmi::Exception ex(
          BCP, "Gis-engine: PostGIS feature query failed: '" + sqlStmt + "'" + gdal_error_suffix());
      if (quiet)
        ex.disableLogging();
      throw ex;
    }

    OGREnvelope bbox;
    pGeometry->getEnvelope(&bbox);

    return bbox;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief The only permitted constructor requires a configfile
 */
// ----------------------------------------------------------------------

Engine::Engine(std::string theFileName) : itsConfigFile(std::move(theFileName)) {}

// ----------------------------------------------------------------------
/*!
 * \brief Initialize the engine
 *
 * Note: We do not wish to delay the initialization of other engines.
 * init() is done in its own thread, hence we read the configuration
 * files here, and hence itsConfig is a pointer instead of an object.
 */
// ----------------------------------------------------------------------

void Engine::init()
{
  try
  {
    itsConfig.reset(new Config(itsConfigFile));

    itsCache.resize(itsConfig->getMaxCacheSize());
    itsFeaturesCache.resize(itsConfig->getMaxCacheSize());
    itsEnvelopeCache.resize(itsConfig->getMaxCacheSize());

    // Register all drivers just once

    Fmi::gdalRegisterAll();

    // Populate the ordinary projected shape cache before publishing readiness.
    for (const auto& entry : itsConfig->getPreloads())
    {
      if (Spine::Reactor::isShuttingDown())
        return;
      try
      {
        const Fmi::SpatialReference crs(entry.crs);
        auto shape = getShape(&crs, entry.map);
        if (shape && !shape->IsEmpty())
          continue;
      }
      catch (const std::exception&)
      {
        // A temporary database failure must leave lazy loading available.
      }
      std::cerr << "Warning: GIS preload failed for " << entry.map.schema << '.'
                << entry.map.table << " (" << entry.crs << ")\n";
    }
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Shutdown the engine
 */
// ----------------------------------------------------------------------

void Engine::shutdown()
{
  std::cout << "  -- Shutdown requested (gis)\n";
}

// ----------------------------------------------------------------------
/*!
 * \brief Return the CRS registry
 */
// ----------------------------------------------------------------------

Spine::CRSRegistry& Engine::getCRSRegistry()
{
  try
  {
    return itsConfig->getCRSRegistry();
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// A viewport can miss the same map on many threads at once. Run the loader
// on the first caller and let the others wait without holding a cache lock.
template <typename Loader>
OGRGeometryPtr Engine::cachedShape(const std::string& key, Loader load) const
{
  if (auto hit = itsCache.find(key))
    return *hit;

  Fmi::check_cancelled();
  std::unique_lock lock(itsShapeMutex);
  if (auto it = itsShapeLoads.find(key); it != itsShapeLoads.end())
  {
    auto result = it->second;
    lock.unlock();
    while (result.wait_for(std::chrono::milliseconds(25)) != std::future_status::ready)
      Fmi::check_cancelled();
    Fmi::check_cancelled();
    return result.get();
  }

  // A previous load may have finished between the miss and taking the lock.
  if (auto hit = itsCache.find(key))
    return *hit;

  std::promise<OGRGeometryPtr> promise;
  auto result = promise.get_future().share();
  auto pending = itsShapeLoads.emplace(key, result).first;
  lock.unlock();
  try
  {
    // The initiating client can disconnect while other requests still need this map.
    Fmi::CancellationScope shared(nullptr);
    auto geom = load();
    // An empty database result or a shape simplified away must not become
    // a permanent blank map. Share it only with the current waiters.
    if (geom && !geom->IsEmpty())
      itsCache.insert(key, geom);
    promise.set_value(geom);
  }
  catch (...)
  {
    promise.set_exception(std::current_exception());
  }
  lock.lock();
  itsShapeLoads.erase(pending);
  lock.unlock();
  Fmi::check_cancelled();
  return result.get();
}

// ----------------------------------------------------------------------
/*!
 * \brief Fetch a shape from the database
 *
 * \param theOptions query options
 */
// ----------------------------------------------------------------------

OGRGeometryPtr Engine::getShape(const Fmi::SpatialReference* theSR,
                                const MapOptions& theOptions) const
{
  try
  {
    // Validate options
    if (theOptions.schema.empty())
      throw Fmi::Exception(BCP, "PostGIS database name missing from map query");
    if (theOptions.table.empty())
      throw Fmi::Exception(BCP, "PostGIS table name missing from map query");

    // schema/table are passed as "schema.table" to GDAL's PG driver and may be
    // request-substitutable, so validate them as strict SQL identifiers.
    validate_identifier(theOptions.schema, "schema name");
    validate_identifier(theOptions.table, "table name");

    // NOTE on theOptions.where: this is a free-form SQL fragment passed verbatim
    // to OGRLayer::SetAttributeFilter(). It cannot be parameterized through the
    // OGR API, so it must originate only from trusted server configuration (WMS
    // product templates), never from raw request parameters. See getFeatures().

    // Find simplified map from the cache

    auto keys = cache_keys(theOptions, theSR);
    const auto& basic_key = keys.first;
    const auto& full_key = keys.second;

    auto basic = [&]
    {
      return cachedShape(basic_key,
                         [&]
                         {
                           auto connection = db_connection(*itsConfig, theOptions.pgname);
                           const auto name = theOptions.schema + "." + theOptions.table;
                           return Fmi::PostGIS::read(theSR, connection, name, theOptions.where);
                         });
    };

    // Skip the pipeline when no simplification has been requested. The new
    // amalgamator and simplifier objects no-op when inactive, but comparing
    // against a default-constructed instance avoids an extra cache write.
    static const Fmi::GeometryAmalgamator default_amalgamator;
    static const Fmi::GeometrySimplifier default_simplifier;
    const bool needs_pipeline =
        theOptions.minarea || theOptions.mindistance || theOptions.coverage ||
        theOptions.amalgamator.hash_value() != default_amalgamator.hash_value() ||
        theOptions.simplifier.hash_value() != default_simplifier.hash_value();

    if (!needs_pipeline)
      return basic();

    // Different simplifications share the database read, but only identical
    // pipelines share the processed geometry.
    return cachedShape(full_key,
                       [&] { return apply_simplification_pipeline(basic(), theOptions); });
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// The GIS cache publishes immutable projected maps. Store only envelopes,
// in traversal order. A weak owner check prevents reuse after eviction even
// if a replacement map is allocated at the same address.
struct Engine::MapBounds
{
  std::weak_ptr<OGRGeometry> source;
  std::once_flag ready;
  std::vector<OGREnvelope> envelopes;
  static void collect(const OGRGeometry& shape,
                      const Fmi::Box& box,
                      OGRGeometryCollection& out,
                      const std::vector<OGREnvelope>* known,
                      std::vector<OGREnvelope>* pending,
                      std::size_t& index);
};

// The box clipper visits collection members in order and puts their results
// into one builder. Keep that order, including holes with their owning polygon.
void Engine::MapBounds::collect(const OGRGeometry& shape,
                                const Fmi::Box& box,
                                OGRGeometryCollection& out,
                                const std::vector<OGREnvelope>* known,
                                std::vector<OGREnvelope>* pending,
                                std::size_t& index)
{
  const auto type = wkbFlatten(shape.getGeometryType());
  if (type == wkbGeometryCollection || type == wkbMultiPolygon || type == wkbMultiLineString)
  {
    const auto& parts = dynamic_cast<const OGRGeometryCollection&>(shape);
    for (int i = 0; i < parts.getNumGeometries(); ++i)
      collect(*parts.getGeometryRef(i), box, out, known, pending, index);
    return;
  }

  if (type == wkbPolygon || type == wkbLineString)
  {
    OGREnvelope bounds;
    if (known && index < known->size())
      bounds = (*known)[index];
    else
    {
      shape.getEnvelope(&bounds);
      // Cap retained envelope payload at 512 KiB per map.
      if (pending && index < 16384)
        pending->push_back(bounds);
    }
    ++index;
    if (bounds.MaxX < box.xmin() || bounds.MinX > box.xmax() ||
        bounds.MaxY < box.ymin() || bounds.MinY > box.ymax())
      return;
  }
  if (out.addGeometry(&shape) != OGRERR_NONE)
    throw Fmi::Exception(BCP, "Could not copy a map feature");
}

OGRGeometryPtr Engine::getShapeCandidates(const OGRGeometryPtr& shape, const Fmi::Box& clipBox) const
{
  if (!shape)
    return {};
  try
  {
    auto candidates = std::make_shared<OGRGeometryCollection>();
    auto lookup = [&]() -> Bounds
    {
      auto hit = itsMapBounds.find(shape.get());
      return hit && (*hit)->source.lock() == shape ? *hit : nullptr;
    };
    auto entry = lookup();
    if (!entry)
    {
      // Only serialize publication. Each map initializes independently.
      std::lock_guard lock(itsShapeMutex);
      entry = lookup();
      if (!entry)
      {
        entry = std::make_shared<MapBounds>();
        entry->source = shape;
        itsMapBounds.upsert(shape.get(), entry);
      }
    }

    // The first reader computes bounds while selecting its own candidates.
    // Publish only a complete vector. If collection throws, call_once retries
    // with an empty vector and the next caller's private collection.
    bool built = false;
    std::size_t index = 0;
    std::call_once(entry->ready, [&] {
      std::vector<OGREnvelope> pending;
      MapBounds::collect(*shape, clipBox, *candidates, nullptr, &pending, index);
      entry->envelopes = std::move(pending);
      built = true;
    });
    if (!built)
      MapBounds::collect(*shape, clipBox, *candidates, &entry->envelopes, nullptr, index);
    candidates->assignSpatialReference(shape->getSpatialReference());
    return candidates;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Failed to select projected map features");
  }
}

Fmi::Features Engine::getFeatures(const MapOptions& theOptions) const
{
  return getFeatures(nullptr, theOptions);
}

Fmi::Features Engine::getFeatures(const Fmi::SpatialReference& theSR,
                                  const MapOptions& theOptions) const
{
  return getFeatures(&theSR, theOptions);
}

Fmi::Features Engine::getFeatures(const Fmi::SpatialReference* theSR,
                                  const MapOptions& theOptions) const
{
  try
  {
    // Validate options
    if (theOptions.schema.empty())
      throw Fmi::Exception(BCP, "PostGIS database name missing from map query");
    if (theOptions.table.empty())
      throw Fmi::Exception(BCP, "PostGIS table name missing from map query");

    // schema/table are passed as "schema.table" to GDAL's PG driver and may be
    // request-substitutable, so validate them as strict SQL identifiers.
    validate_identifier(theOptions.schema, "schema name");
    validate_identifier(theOptions.table, "table name");

    // NOTE on theOptions.where: this is a free-form SQL fragment passed verbatim
    // to OGRLayer::SetAttributeFilter() and cannot be parameterized through the
    // OGR API. It must originate only from trusted server configuration, never
    // from raw request parameters. Residual injection risk lives entirely here.

    // Find simplified map from the cache
    auto keys = cache_keys(theOptions, theSR);
    const auto& basic_key = keys.first;
    const auto& full_key = keys.second;

    auto obj = itsFeaturesCache.find(full_key);
    if (obj)
      return *obj;

    Fmi::Features ret;

    // Find full map from the cache
    obj = itsFeaturesCache.find(basic_key);
    if (obj)
    {
      ret = *obj;
    }
    else
    {
      // Read it from the database
      auto connection = db_connection(*itsConfig, theOptions.pgname);

      std::string name = theOptions.schema + "." + theOptions.table;
      ret = Fmi::PostGIS::read(theSR, connection, name, theOptions.fieldnames, theOptions.where);

      // Set axis mapping strategy so that user does not have to clone spatial references which was
      // bugged in proj 9.0. This must be done before the features are shared through the cache,
      // since modifying a spatial reference is not thread safe.
      for (const auto& ptr : ret)
      {
        if (ptr && ptr->geom && ptr->geom->getSpatialReference() != nullptr)
        {
          const OGRSpatialReference* sr = ptr->geom->getSpatialReference();
          // FIXME: real fix required instead of casting away const
          const_cast<OGRSpatialReference*>(sr)->SetAxisMappingStrategy(OAMS_TRADITIONAL_GIS_ORDER);
        }
      }

      // Cache the result if it's not empty
      if (!ret.empty())
        itsFeaturesCache.insert(basic_key, ret);
    }

    // If no simplification was requested we're done. Note that the
    // amalgamator is intentionally not honoured on the per-feature path
    // (see simplify() above).
    static const Fmi::GeometrySimplifier default_simplifier;
    const bool needs_simplify =
        theOptions.minarea || theOptions.mindistance ||
        theOptions.simplifier.hash_value() != default_simplifier.hash_value();
    if (!needs_simplify)
      return ret;

    // Apply simplification options

    Fmi::Features newfeatures = simplify(ret, theOptions);

    // Cache the result
    if (!newfeatures.empty())
      itsFeaturesCache.insert(full_key, newfeatures);

    return newfeatures;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

// ----------------------------------------------------------------------
/*!
 * \brief Fetch meta data (timesteps and bounding box) from db
 *
 * \param theOptions query options
 */
// ----------------------------------------------------------------------

MetaData Engine::getMetaData(const MetaDataQueryOptions& theOptions) const
{
  try
  {
    MetaData metadata;

    // Validate request-influenceable identifiers before they reach any SQL context
    validate_identifier(theOptions.schema, "schema name");
    validate_identifier(theOptions.table, "table name");
    if (!theOptions.geometry_column.empty())
      validate_identifier(theOptions.geometry_column, "geometry column name");
    if (theOptions.time_column)
      validate_identifier(*theOptions.time_column, "time column name");

    auto connection = db_connection(*itsConfig, theOptions.pgname);

    // Get time always in UTC
    connection->ExecuteSQL("SET TIME ZONE UTC", nullptr, nullptr);

    // 1) Get timesteps
    if (theOptions.time_column)
    {
      auto timestep = itsConfig->getTableTimeStep(theOptions.schema, theOptions.table);
      if (!timestep)
        read_timesteps(connection, theOptions, metadata);  // List all available times
      else
        read_time_interval(connection, theOptions, *timestep, metadata);
    }

    // 2) Get bounding box
    metadata.xmin = 0.0;
    metadata.ymin = 0.0;
    metadata.xmax = 0.0;
    metadata.ymax = 0.0;

    // Cache envelopes. We assume no need to reduce envelope sizes when old data is deleted
    auto hash = theOptions.hash_value();
    if (theOptions.time_column && !metadata.timesteps.empty())
    {
      const auto& last_time = metadata.timesteps.back();
      Fmi::hash_merge(hash, Fmi::to_iso_string(last_time));
    }

    auto obj = itsEnvelopeCache.find(hash);
    if (obj)
    {
      metadata.xmin = obj->MinX;
      metadata.ymin = obj->MinY;
      metadata.xmax = obj->MaxX;
      metadata.ymax = obj->MaxY;
      return metadata;
    }

    OGREnvelope table_envelope = getTableEnvelope(connection,
                                                  theOptions.schema,
                                                  theOptions.table,
                                                  theOptions.geometry_column,
                                                  itsConfig->quiet());

    // convert source spatial reference system to EPSG:4326
    int epsg = getEpsgCode(
        connection, theOptions.schema, theOptions.table, theOptions.geometry_column, *itsConfig);

    Fmi::SpatialReference source(epsg);

    // The edge of the native envelope is followed, and a pole inside it is noticed
    OGREnvelope geo_envelope;
    const bool ok = geographicEnvelope(table_envelope, source, geo_envelope);

    if (ok)
    {
      table_envelope = geo_envelope;
      metadata.xmin = table_envelope.MinX;
      metadata.ymin = table_envelope.MinY;
      metadata.xmax = table_envelope.MaxX;
      metadata.ymax = table_envelope.MaxY;
    }
    else
    {
      // Cache the zeros returned instead, or the next call would return something else.
      table_envelope.MinX = 0;
      table_envelope.MinY = 0;
      table_envelope.MaxX = 0;
      table_envelope.MaxY = 0;
    }

    itsEnvelopeCache.insert(hash, table_envelope);

    return metadata;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

void Engine::populateGeometryStorage(const PostGISIdentifierVector& thePostGISIdentifiers,
                                     GeometryStorage& theGeometryStorage) const
{
  try
  {
    // If geometries with same name and type came from the same table (like roads) they are merged
    // into one. Geometries with same name and type came are not merged if they are from different
    // tables, for example same city can be in different tables (like esri.europe_cities_eureffin
    // and natural_earth.world_populated_places)
    std::map<std::string, std::string> geomid_pgkey_map;

    // This set is to prevent multiple readings of the same data source
    // 'pgname:schema:table:field'
    std::set<std::string> pgKeys;

    for (const auto& pgId : thePostGISIdentifiers)
    {
      if (Spine::Reactor::isShuttingDown())
        return;

      std::string pgKey = pgId.key();

      if (pgKeys.find(pgKey) != pgKeys.end())
        continue;

      pgKeys.insert(pgKey);

      SmartMet::Engine::Gis::MapOptions mo;
      mo.pgname = pgId.pgname;
      mo.schema = pgId.schema;
      mo.table = pgId.table;
      mo.fieldnames.insert(pgId.field);

      Fmi::SpatialReference srs("WGS84");

      Fmi::Features features = getFeatures(srs, mo);

      for (const auto& feature : features)
      {
        const OGRGeometry* geom = feature->geom.get();

        if (geom == nullptr)
          continue;

        Fmi::Attribute attribute = feature->attributes.at(pgId.field);
        AttributeToString ats;
        std::string geomName = std::visit(ats, attribute);
        geomName += pgId.source_name;

        // Geometry name can not be empty, since it is used for example in timeseries queries
        // like 'place=helsinki'
        if (geomName.empty())
          continue;

        // Convert to lower case
        normalize_string(geomName);

        OGRwkbGeometryType geomType = geom->getGeometryType();

        if (is_handled_geometry(geomid_pgkey_map, geomName, geomType, pgKey))
          continue;

        add_geometry(theGeometryStorage.itsGeometries, geomName, geomType, geom);

        std::string svgString = Fmi::OGR::exportToSvg(*geom, Fmi::Box::identity(), 6);

        if (geomType == wkbPolygon || geomType == wkbMultiPolygon)
        {
#ifdef MYDEBUG
          cout << "POLYGON in SVG format: " << svgString << endl;
#endif
          // Polygons with the same name are merged like the lines and the geometries
          theGeometryStorage.itsPolygons[geomName].append(svgString);
        }
        else if (geomType == wkbLineString || geomType == wkbMultiLineString)
        {
#ifdef MYDEBUG
          std::cout << "LINE in SVG format: " << svgString << std::endl;
#endif
          theGeometryStorage.itsLines[geomName].append(svgString);
        }
        else if (geomType == wkbPoint)
        {
          const auto* ogrPoint = reinterpret_cast<const OGRPoint*>(geom);
          theGeometryStorage.itsPoints[geomName] =
              std::make_pair(ogrPoint->getX(), ogrPoint->getY());
        }
      }
    }
    // Add quotation mark in the beginning and in the end
    quote_svg_strings(theGeometryStorage.itsLines);
    quote_svg_strings(theGeometryStorage.itsPolygons);
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

Fmi::Cache::CacheStatistics Engine::getCacheStats() const
{
  Fmi::Cache::CacheStatistics ret;

  ret.emplace("Gis::feature_bounds", itsMapBounds.statistics());
  ret.insert(std::make_pair("Gis::geometry_cache", itsCache.statistics()));
  ret.insert(std::make_pair("Gis::features_cache", itsFeaturesCache.statistics()));
  ret.insert(std::make_pair("Gis::envelope_cache", itsEnvelopeCache.statistics()));
  // One line, not two: the gis library used to keep a parsed OGRSpatialReference in
  // one cache and the values derived from it in another, both keyed by the same
  // definition string. They are now a single store, so SpatialReference::getCacheStats()
  // and OGRSpatialReferenceFactory::getCacheStats() describe it identically and
  // reporting both merely printed the same numbers under two names.
  ret.insert(std::make_pair("Gis::gis-library::spatial_reference_cache",
                            Fmi::SpatialReference::getCacheStats()));
  ret.insert(std::make_pair("Gis::gis-library::coordinate_matrix_cache",
                            Fmi::CoordinateMatrixCache::getCacheStats()));
  ret.insert(std::make_pair("Gis::gis-library::epsginfo_cache", Fmi::EPSGInfo::getCacheStats()));

  return ret;
}

}  // namespace Gis
}  // namespace Engine
}  // namespace SmartMet

// DYNAMIC MODULE CREATION TOOLS

extern "C" void* engine_class_creator(const char* configfile, void* /* user_data */)
{
  return new SmartMet::Engine::Gis::Engine(configfile);
}

extern "C" const char* engine_name()
{
  return "Gis";
}
// ======================================================================
