#include "../gis/GeometryStorage.h"
#include "../gis/MapOptions.h"
#include "../gis/MetaData.h"
#include "Engine.h"
#include "GdalUtils.h"
#include "Normalize.h"
#include <gis/OGR.h>
#include <gis/SpatialReference.h>
#include <gis/Types.h>
#include <macgyver/Cancellation.h>
#include <regression/tframe.h>
#include <spine/Options.h>
#include <spine/Reactor.h>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <exception>
#include <geos_c.h>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <iostream>
#include <map>
#include <memory>
#include <ogr_geometry.h>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <variant>
#include <vector>

using namespace std;

std::shared_ptr<SmartMet::Engine::Gis::Engine> gengine;

namespace Tests
{
// ----------------------------------------------------------------------

void getFeatures()
{
  SmartMet::Engine::Gis::MapOptions options;
  options.pgname = "";
  options.schema = "public";
  options.table = "varoalueet";
  options.fieldnames.insert("numero");

  auto features = gengine->getFeatures(options);

  for (const auto& feature : features)
  {
    if (!feature->geom || feature->geom->IsEmpty() != 0)
      TEST_FAILED("Encountered an empty geometry");

    try
    {
      const auto& value = feature->attributes.at("numero");
      if (!std::holds_alternative<int>(value) && !std::holds_alternative<std::int64_t>(value))
        TEST_FAILED("Expecting find 'numero' values to be integers");
    }
    catch (...)
    {
      TEST_FAILED("Failed to read field 'numero'");
    }
  }

  TEST_PASSED();
}

// ----------------------------------------------------------------------

// Identifier validation must reject request-influenceable schema/table
// names containing SQL metacharacters before any query is built. This
// runs entirely in the engine (no database access) as the check happens
// before db_connection().

void sqlInjectionRejected()
{
  const std::vector<std::string> evil = {
      "public; DROP TABLE varoalueet; --",
      "public\"; DROP TABLE x; --",
      "public.varoalueet",  // dot would collapse schema and table
      "public'",
      "1public",
      "",
      "public varoalueet"};

  for (const auto& bad : evil)
  {
    // Malicious schema name
    {
      SmartMet::Engine::Gis::MapOptions options;
      options.schema = bad;
      options.table = "varoalueet";
      bool threw = false;
      try
      {
        gengine->getFeatures(options);
      }
      catch (...)
      {
        threw = true;
      }
      if (!threw)
        TEST_FAILED("Malicious schema name was not rejected: '" + bad + "'");
    }

    // Malicious table name
    {
      SmartMet::Engine::Gis::MapOptions options;
      options.schema = "public";
      options.table = bad;
      bool threw = false;
      try
      {
        gengine->getFeatures(options);
      }
      catch (...)
      {
        threw = true;
      }
      if (!threw)
        TEST_FAILED("Malicious table name was not rejected: '" + bad + "'");
    }

    // Malicious time_column via getMetaData
    {
      SmartMet::Engine::Gis::MetaDataQueryOptions options;
      options.schema = "public";
      options.table = "varoalueet";
      options.geometry_column = "geom";
      options.time_column = bad;
      bool threw = false;
      try
      {
        gengine->getMetaData(options);
      }
      catch (...)
      {
        threw = true;
      }
      if (!threw)
        TEST_FAILED("Malicious time_column was not rejected: '" + bad + "'");
    }
  }

  TEST_PASSED();
}

// ----------------------------------------------------------------------

namespace
{
SmartMet::Engine::Gis::MapOptions finland()
{
  SmartMet::Engine::Gis::MapOptions options;
  options.schema = "natural_earth";
  options.table = "admin_0_countries";
  options.where = "iso_a2='FI'";
  return options;
}

OGREnvelope envelope(const OGRGeometry& theGeom)
{
  OGREnvelope env;
  theGeom.getEnvelope(&env);
  return env;
}

int count_parts(const OGRGeometry& theGeom)
{
  const auto* collection = dynamic_cast<const OGRGeometryCollection*>(&theGeom);
  return collection ? collection->getNumGeometries() : 1;
}
}  // namespace

void projectedPreload()
{
  const SmartMet::Spine::SmartMetEngine& engine = *gengine;
  auto stats = [&] { return engine.getCacheStats().at("Gis::geometry_cache"); };
  const auto before = stats();
  const Fmi::SpatialReference web("EPSG:3857");
  auto shape = gengine->getShape(&web, finland());
  if (!shape || shape->IsEmpty() || stats().hits != before.hits + 1)
    TEST_FAILED("First request should hit the configured projected map");

  auto other = finland();
  other.where = "iso_a2='SE'";
  auto sweden = gengine->getShape(&web, other);
  const Fmi::SpatialReference geographic("EPSG:4326");
  auto unprojected = gengine->getShape(&geographic, finland());
  if (!sweden || !unprojected || shape == sweden || shape == unprojected ||
      stats().hits != before.hits + 1)
    TEST_FAILED("Different filters and projections should miss the preloaded map");
  TEST_PASSED();
}

// Start a viewport on a cold key. Even and odd callers share the database
// read, but the simplified geometry must have its own cache entry.
void concurrentShapes()
{
  auto options = finland();
  options.where = "iso_a2='SE'";
  std::promise<void> start;
  auto go = start.get_future().share();
  std::vector<std::future<OGRGeometryPtr>> tasks;
  for (int i = 0; i < 16; ++i)
    tasks.push_back(std::async(std::launch::async,
                               [go, options, i]() mutable
                               {
                                 if (i % 2)
                                   options.minarea = 1000;
                                 go.wait();
                                 return gengine->getShape(nullptr, options);
                               }));
  start.set_value();
  auto original = tasks[0].get();
  auto simplified = tasks[1].get();
  if (!original || !simplified || original == simplified || simplified->IsEmpty())
    TEST_FAILED("The original and simplified shapes should be distinct");
  for (std::size_t i = 2; i < tasks.size(); ++i)
    if (tasks[i].get() != (i % 2 ? simplified : original))
      TEST_FAILED("Concurrent callers did not share the same geometry");
  if (gengine->getShape(nullptr, options) != original)
    TEST_FAILED("A warm request should reuse the original geometry");
  options.minarea = 1000;
  if (gengine->getShape(nullptr, options) != simplified)
    TEST_FAILED("A warm request should reuse the simplified geometry");
  TEST_PASSED();
}

void shapeRetries()
{
  auto options = finland();
  options.where = "iso_a2='XX'";
  auto first = gengine->getShape(nullptr, options);
  auto second = gengine->getShape(nullptr, options);
  if (first && first == second)
    TEST_FAILED("An empty shape was retained");

  options.where = "iso_a2='NO'";
  auto token = std::make_shared<Fmi::CancellationToken>();
  token->cancel();
  bool cancelled = false;
  try
  {
    Fmi::CancellationScope scope(token);
    gengine->getShape(nullptr, options);
  }
  catch (...)
  {
    cancelled = true;
  }
  auto retry = gengine->getShape(nullptr, options);
  if (!cancelled || !retry || retry->IsEmpty())
    TEST_FAILED("A cancelled request should not prevent a later load");
  TEST_PASSED();
}

void concurrentFeatureBounds()
{
  struct CountingLine : OGRLineString
  {
    using OGRLineString::getEnvelope;
    mutable std::atomic<int> calls{0};
    bool failFirst = false;
    void getEnvelope(OGREnvelope* env) const override
    {
      if (++calls == 1 && failFirst)
        throw std::runtime_error("Injected envelope failure");
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      OGRLineString::getEnvelope(env);
    }
  };
  auto source = std::make_shared<OGRGeometryCollection>();
  auto* line = new CountingLine;
  line->addPoint(1, 1);
  line->addPoint(1, 2);
  source->addGeometryDirectly(line);
  const Fmi::Box west(0, 0, 10, 10);
  const Fmi::Box east(20, 0, 30, 10);
  std::promise<void> start;
  auto go = start.get_future().share();
  std::vector<std::future<OGRGeometryPtr>> requests;
  for (int i = 0; i < 16; ++i)
    requests.push_back(std::async(std::launch::async, [&, i] {
      go.wait();
      return gengine->getShapeCandidates(source, i % 2 ? east : west);
    }));
  start.set_value();
  for (int i = 0; i < 16; ++i)
    if (requests[i].get()->IsEmpty() != (i % 2))
      TEST_FAILED("Incorrect concurrent feature selection");
  if (line->calls != 1)
    TEST_FAILED("Envelope calculations: " + std::to_string(line->calls.load()));

  auto retry = std::make_shared<OGRGeometryCollection>();
  auto* failing = new CountingLine;
  failing->failFirst = true;
  failing->addPoint(21, 1);
  failing->addPoint(21, 2);
  retry->addGeometry(line);
  retry->addGeometryDirectly(failing);
  bool threw = false;
  try
  {
    gengine->getShapeCandidates(retry, west);
  }
  catch (...)
  {
    threw = true;
  }
  if (!threw || gengine->getShapeCandidates(retry, east)->IsEmpty() ||
      gengine->getShapeCandidates(retry, east)->IsEmpty() || failing->calls != 2)
    TEST_FAILED("Failed initialization should retry and cache complete bounds");
  TEST_PASSED();
}

void featureBounds()
{
  // Exercise the same source from independent consumers and verify that
  // editing a candidate collection cannot affect the shared geometry.
  auto source = std::make_shared<OGRGeometryCollection>();
  for (int x : {1, 21})
  {
    OGRLineString line;
    line.addPoint(x, 1);
    line.addPoint(x, 4);
    source->addGeometry(&line);
  }
  const Fmi::Box west(0, 0, 10, 10);
  const Fmi::Box east(20, 0, 30, 10);
  auto first = gengine->getShapeCandidates(source, west);
  first->empty();
  const SmartMet::Spine::SmartMetEngine& engine = *gengine;
  const auto before = engine.getCacheStats().at("Gis::feature_bounds");
  std::vector<std::future<OGRGeometryPtr>> requests;
  for (int i = 0; i < 16; ++i)
    requests.push_back(std::async(std::launch::async, [&, i] {
      return gengine->getShapeCandidates(source, i % 2 ? east : west);
    }));
  for (int i = 0; i < 16; ++i)
  {
    auto result = requests[i].get();
    if (result->exportToWkt() !=
        (i % 2 ? "GEOMETRYCOLLECTION (LINESTRING (21 1,21 4))"
               : "GEOMETRYCOLLECTION (LINESTRING (1 1,1 4))"))
      TEST_FAILED("Incorrect feature selection");
  }
  const auto after = engine.getCacheStats().at("Gis::feature_bounds");
  if (after.hits != before.hits + 16 || source->getNumGeometries() != 2)
    TEST_FAILED("Expected shared bounds and independent results");

  // A replaced map may have the exact address of a previously cached map.
  OGRGeometryCollection slot;
  for (int x : {21, 1})
  {
    slot.empty();
    OGRLineString line;
    line.addPoint(x, 2);
    line.addPoint(x, 3);
    slot.addGeometry(&line);
    OGRGeometryPtr owner(&slot, [](OGRGeometry*) {});
    std::weak_ptr<OGRGeometry> weak = owner;
    auto result = gengine->getShapeCandidates(owner, west);
    owner.reset();
    if (!weak.expired() || (!result->IsEmpty()) != (x == 1))
      TEST_FAILED("Source retained or stale bounds reused");
  }
  TEST_PASSED();
}

void getShape()
{
  // Without a spatial reference the shape is in the native WGS84 coordinates
  auto geom = gengine->getShape(nullptr, finland());
  if (!geom || geom->IsEmpty())
    TEST_FAILED("Finland should not be empty");
  auto env = envelope(*geom);
  if (std::abs(env.MinX - 20.6232) > 1e-3 || std::abs(env.MaxX - 31.5695) > 1e-3 ||
      std::abs(env.MinY - 59.8112) > 1e-3 || std::abs(env.MaxY - 70.0753) > 1e-3)
    TEST_FAILED("Finland envelope is wrong: " + std::to_string(env.MinX) + "," +
                std::to_string(env.MinY) + "," + std::to_string(env.MaxX) + "," +
                std::to_string(env.MaxY));

  // Projected to ETRS-TM35FIN
  Fmi::SpatialReference tm35("EPSG:3067");
  auto projected = gengine->getShape(&tm35, finland());
  if (!projected || projected->IsEmpty())
    TEST_FAILED("Projected Finland should not be empty");
  env = envelope(*projected);
  if (env.MinX < 0 || env.MaxX > 800000 || env.MinY < 6600000 || env.MaxY > 7800000)
    TEST_FAILED("Projected Finland envelope is outside the expected range: " +
                std::to_string(env.MinX) + "," + std::to_string(env.MinY) + "," +
                std::to_string(env.MaxX) + "," + std::to_string(env.MaxY));

  // The cached result must be identical
  auto again = gengine->getShape(nullptr, finland());
  if (Fmi::OGR::exportToWkt(*again) != Fmi::OGR::exportToWkt(*geom))
    TEST_FAILED("Repeated requests should return the same shape");

  // The database is part of the request: a cached shape of another database must not be used
  {
    auto other = finland();
    other.pgname = "no_such_database";
    bool failed = false;
    try
    {
      gengine->getShape(nullptr, other);
    }
    catch (...)
    {
      failed = true;
    }
    if (!failed)
      TEST_FAILED("A shape request for an unknown database should fail");
  }

  // A where clause matching nothing gives an empty result
  auto options = finland();
  options.where = "iso_a2='XX'";
  auto nothing = gengine->getShape(nullptr, options);
  if (nothing && !nothing->IsEmpty())
    TEST_FAILED("A where clause matching nothing should give an empty shape");

  TEST_PASSED();
}

// ----------------------------------------------------------------------

// A feature which cannot be projected to the requested spatial reference has no geometry.
// Removing small polygons must drop such features instead of dereferencing a null pointer.

void getFeaturesWithoutGeometry()
{
  SmartMet::Engine::Gis::MapOptions options;
  options.schema = "natural_earth";
  options.table = "admin_0_countries";
  options.fieldnames.insert("iso_a2");

  // Only one side of the globe is visible in the orthographic projection
  Fmi::SpatialReference ortho("+proj=ortho +lat_0=60 +lon_0=25 +datum=WGS84 +units=m +no_defs");

  auto features = gengine->getFeatures(ortho, options);

  std::size_t missing = 0;
  for (const auto &feature : features)
    if (!feature->geom)
      ++missing;

  if (missing == 0)
    TEST_FAILED("Expecting some countries to have no geometry in an orthographic projection");

  options.minarea = 1;
  auto bigfeatures = gengine->getFeatures(ortho, options);

  // The features without a geometry are dropped like the ones which are too small
  if (bigfeatures.empty() || bigfeatures.size() > features.size() - missing)
    TEST_FAILED("Expecting at most " + std::to_string(features.size() - missing) +
                " features, got " + std::to_string(bigfeatures.size()));

  for (const auto &feature : bigfeatures)
    if (!feature->geom)
      TEST_FAILED("Encountered a feature without a geometry");

  TEST_PASSED();
}

// ----------------------------------------------------------------------

void getFeatureAttributes()
{
  SmartMet::Engine::Gis::MapOptions options;
  options.schema = "natural_earth";
  options.table = "admin_0_countries";
  options.where = "iso_a2 IN ('FI','SE','EE')";
  options.fieldnames.insert("iso_a2");
  options.fieldnames.insert("name");

  auto features = gengine->getFeatures(options);
  if (features.size() != 3)
    TEST_FAILED("Expected 3 countries, got " + std::to_string(features.size()));

  std::set<std::string> names;
  for (const auto& feature : features)
  {
    const auto& code = std::get<std::string>(feature->attributes.at("iso_a2"));
    const auto& name = std::get<std::string>(feature->attributes.at("name"));
    names.insert(code + ":" + name);
    if (!feature->geom || feature->geom->IsEmpty())
      TEST_FAILED("Empty geometry for " + name);
  }
  if (names != std::set<std::string>{"EE:Estonia", "FI:Finland", "SE:Sweden"})
    TEST_FAILED("Unexpected country attributes");

  TEST_PASSED();
}

// ----------------------------------------------------------------------

void minarea()
{
  // Removing polygons smaller than 1000 km^2 drops small islands but keeps the mainland
  auto options = finland();
  auto full = gengine->getShape(nullptr, options);
  options.minarea = 1000;
  auto despeckled = gengine->getShape(nullptr, options);
  if (!despeckled || despeckled->IsEmpty())
    TEST_FAILED("The mainland should survive minarea=1000");
  if (count_parts(*despeckled) > count_parts(*full))
    TEST_FAILED("minarea should not add polygons");
  if (count_parts(*full) > 1 && count_parts(*despeckled) == count_parts(*full))
    TEST_FAILED("minarea=1000 should remove some of the " + std::to_string(count_parts(*full)) +
                " polygons");
  TEST_PASSED();
}

// ----------------------------------------------------------------------

// Polygons with the same name in the same table are merged into one geometry, and the SVG
// path of the name must then cover them all. It used to be the path of the last polygon only.

void populateGeometryStorage()
{
  using SmartMet::Engine::Gis::postgis_identifier;

  // Each municipality of Finland is a row, the name is that of its region
  postgis_identifier id;
  id.schema = "fminames";
  id.table = "kunnat";
  id.field = "maaknimi";

  SmartMet::Engine::Gis::GeometryStorage storage;
  gengine->populateGeometryStorage({id}, storage);

  const std::string name = "Kainuu";

  if (!storage.isPolygon(name))
    TEST_FAILED("Region " + name + " should be a polygon");

  const auto *geom = storage.getOGRGeometry(name, wkbMultiPolygon);
  if (geom == nullptr)
    TEST_FAILED("Found no geometry for region " + name);

  OGREnvelope expected;
  geom->getEnvelope(&expected);

  // Extract the coordinates from the path
  auto svg = storage.getSVGPath(name);
  for (auto &c : svg)
    if (c != '-' && c != '.' && (c < '0' || c > '9'))
      c = ' ';

  OGREnvelope obtained;
  std::istringstream in(svg);
  double x = 0;
  double y = 0;
  while (in >> x >> y)
    obtained.Merge(x, y);

  if (std::abs(obtained.MinX - expected.MinX) > 1e-4 ||
      std::abs(obtained.MinY - expected.MinY) > 1e-4 ||
      std::abs(obtained.MaxX - expected.MaxX) > 1e-4 ||
      std::abs(obtained.MaxY - expected.MaxY) > 1e-4)
    TEST_FAILED("The SVG path of " + name + " should cover " + std::to_string(expected.MinX) +
                "," + std::to_string(expected.MinY) + "," + std::to_string(expected.MaxX) + "," +
                std::to_string(expected.MaxY) + ", got " + std::to_string(obtained.MinX) + "," +
                std::to_string(obtained.MinY) + "," + std::to_string(obtained.MaxX) + "," +
                std::to_string(obtained.MaxY));

  TEST_PASSED();
}

// ----------------------------------------------------------------------

// The metadata of a table must be the same on every call. If the bounding box could not be
// converted to WGS84, the first call returned zeros and the following ones the failed
// coordinates from the cache.

void getMetaDataTwice()
{
  SmartMet::Engine::Gis::MetaDataQueryOptions options;
  options.schema = "mml";
  options.table = "finland_seadepth_1m_eureffin";
  options.geometry_column = "the_geom";

  auto bbox = [&options]() -> std::string
  {
    auto metadata = gengine->getMetaData(options);
    return std::to_string(metadata.xmin) + "," + std::to_string(metadata.ymin) + "," +
           std::to_string(metadata.xmax) + "," + std::to_string(metadata.ymax);
  };

  // The test configuration has a bounding box for the table which cannot be converted
  auto first = bbox();
  auto second = bbox();

  if (first != second)
    TEST_FAILED("The bounding box changed from " + first + " to " + second);
  if (first != "0.000000,0.000000,0.000000,0.000000")
    TEST_FAILED("Expected a bounding box of zeros when the conversion fails, got " + first);

  TEST_PASSED();
}

// ----------------------------------------------------------------------

// The default EPSG of the configuration applies to tables whose geometries have no SRID.
// It used to apply to empty tables only, and the metadata of other tables was refused.

void getMetaDataWithoutSRID()
{
  SmartMet::Engine::Gis::MetaDataQueryOptions options;
  options.schema = "fminames";
  options.table = "kunnat";
  options.geometry_column = "the_geom";

  // The coordinates of the municipalities of Finland are longitudes and latitudes, as in the
  // default EPSG:4326 of the test configuration
  try
  {
    auto metadata = gengine->getMetaData(options);
    if (std::abs(metadata.xmin - 19.0832) > 0.001 || std::abs(metadata.ymin - 59.4541) > 0.001 ||
        std::abs(metadata.xmax - 31.5860) > 0.001 || std::abs(metadata.ymax - 70.0923) > 0.001)
      TEST_FAILED("Expected bounding box 19.0832,59.4541,31.5860,70.0923 for kunnat, got " +
                  std::to_string(metadata.xmin) + "," + std::to_string(metadata.ymin) + "," +
                  std::to_string(metadata.xmax) + "," + std::to_string(metadata.ymax));
  }
  catch (const std::exception &e)
  {
    TEST_FAILED(std::string("Failed to get the metadata of a table without a SRID: ") + e.what());
  }

  TEST_PASSED();
}

// ----------------------------------------------------------------------

// The geographic bounding box of a projected table must cover all the data. It used to be
// made of the two corners of the native envelope, which in EPSG:3067 leaves out the west
// and north of Finland.

void getMetaDataProjected()
{
  SmartMet::Engine::Gis::MetaDataQueryOptions options;
  options.schema = "mml";
  options.table = "finland_province_1m_eureffin";
  options.geometry_column = "the_geom";

  // The provinces cover 19.083,59.454 ... 31.587,70.092 in WGS84
  auto metadata = gengine->getMetaData(options);
  auto box = std::to_string(metadata.xmin) + "," + std::to_string(metadata.ymin) + "," +
             std::to_string(metadata.xmax) + "," + std::to_string(metadata.ymax);
  if (metadata.xmin > 19.083 || metadata.ymin > 59.454 || metadata.xmax < 31.587 ||
      metadata.ymax < 70.092)
    TEST_FAILED("The bounding box " + box + " does not cover 19.083,59.454,31.587,70.092");
  if (metadata.xmin < 15 || metadata.ymin < 59 || metadata.xmax > 34 || metadata.ymax > 71)
    TEST_FAILED("The bounding box " + box + " is far too large");

  TEST_PASSED();
}

// ----------------------------------------------------------------------

namespace
{
std::size_t count_points(const OGRGeometry& theGeom)
{
  if (const auto* coll = dynamic_cast<const OGRGeometryCollection*>(&theGeom))
  {
    std::size_t n = 0;
    for (int i = 0; i < coll->getNumGeometries(); i++)
      n += count_points(*coll->getGeometryRef(i));
    return n;
  }
  if (const auto* poly = dynamic_cast<const OGRPolygon*>(&theGeom))
  {
    std::size_t n = poly->getExteriorRing() ? poly->getExteriorRing()->getNumPoints() : 0;
    for (int i = 0; i < poly->getNumInteriorRings(); i++)
      n += poly->getInteriorRing(i)->getNumPoints();
    return n;
  }
  return 0;
}

// The Yla-Savo municipalities: a valid coverage of 7 polygons
SmartMet::Engine::Gis::MapOptions yla_savo()
{
  SmartMet::Engine::Gis::MapOptions options;
  options.schema = "fminames";
  options.table = "kunnat";
  options.where = "kuntano IN (140, 239, 263, 402, 595, 762, 925)";
  return options;
}
}  // namespace

void coverage()
{
  // Simplified together, the municipalities stay a coverage: shared borders are one line, no gaps
  auto options = yla_savo();
  auto full = gengine->getShape(nullptr, options);
  options.coverage = 0.02;  // degrees
  auto simplified = gengine->getShape(nullptr, options);
  if (!full || !simplified)
    TEST_FAILED("Expected a shape");
  if (count_parts(*full) != 7 || count_parts(*simplified) != 7)
    TEST_FAILED("Expected 7 municipalities, got " + std::to_string(count_parts(*full)) + " and " +
                std::to_string(count_parts(*simplified)));
  if (count_points(*simplified) >= count_points(*full))
    TEST_FAILED("Expected fewer points: " + std::to_string(count_points(*simplified)) + " of " +
                std::to_string(count_points(*full)));

  GEOSContextHandle_t ctx = OGRGeometry::createGEOSContext();
  GEOSGeom g = simplified->exportToGEOS(ctx);
  const int valid = GEOSCoverageIsValid_r(ctx, g, 0, nullptr);
  GEOSGeom_destroy_r(ctx, g);
  OGRGeometry::freeGEOSContext(ctx);
  if (valid != 1)
    TEST_FAILED("The simplified municipalities are not a valid coverage");

  if (gengine->getShape(nullptr, options) != simplified)
    TEST_FAILED("The simplified shape should come from the cache");
  TEST_PASSED();
}

// ----------------------------------------------------------------------

// A pole inside a projected bounding box is not on the edge of the box: the geographic box
// must reach the pole and cover all longitudes.

void geographicEnvelope()
{
  using SmartMet::Engine::Gis::geographicEnvelope;

  auto str = [](const OGREnvelope& e)
  {
    return std::to_string(e.MinX) + "," + std::to_string(e.MinY) + "," + std::to_string(e.MaxX) +
           "," + std::to_string(e.MaxY);
  };
  auto box = [](double x1, double y1, double x2, double y2)
  {
    OGREnvelope e;
    e.MinX = x1;
    e.MinY = y1;
    e.MaxX = x2;
    e.MaxY = y2;
    return e;
  };

  OGREnvelope geo;

  // Arctic polar stereographic, the pole in the middle. The corners are at about 77.2N.
  if (!geographicEnvelope(box(-1e6, -1e6, 1e6, 1e6), Fmi::SpatialReference(3995), geo))
    TEST_FAILED("Failed to convert the arctic box");
  if (geo.MinX != -180 || geo.MaxX != 180 || geo.MaxY != 90 || geo.MinY < 76 || geo.MinY > 78)
    TEST_FAILED("Arctic box with the pole: got " + str(geo));

  // The same projection, the pole outside the box
  if (!geographicEnvelope(box(1e6, -5e5, 2e6, 5e5), Fmi::SpatialReference(3995), geo))
    TEST_FAILED("Failed to convert the arctic box without the pole");
  if (geo.MaxY > 81.5 || geo.MinY < 69 || geo.MinX < 60 || geo.MaxX > 120)
    TEST_FAILED("Arctic box without the pole: got " + str(geo));

  // Antarctic polar stereographic, the pole inside but not in the middle
  if (!geographicEnvelope(box(-2e5, -3e6, 3e6, 1e5), Fmi::SpatialReference(3031), geo))
    TEST_FAILED("Failed to convert the antarctic box");
  if (geo.MinX != -180 || geo.MaxX != 180 || geo.MinY != -90 || geo.MaxY > -40)
    TEST_FAILED("Antarctic box with the pole: got " + str(geo));

  // In latitudes and longitudes the pole is a line: the longitudes are not widened
  if (!geographicEnvelope(box(20, 60, 30, 90), Fmi::SpatialReference(4326), geo))
    TEST_FAILED("Failed to convert the geographic box");
  if (std::abs(geo.MinX - 20) > 1e-6 || std::abs(geo.MaxX - 30) > 1e-6 ||
      std::abs(geo.MinY - 60) > 1e-6 || std::abs(geo.MaxY - 90) > 1e-6)
    TEST_FAILED("Geographic box to the pole: got " + str(geo));

  // Transverse Mercator far from the poles
  if (!geographicEnvelope(box(60000, 6600000, 740000, 7780000), Fmi::SpatialReference(3067), geo))
    TEST_FAILED("Failed to convert the EPSG:3067 box");
  if (geo.MinX < 15 || geo.MaxX > 34 || geo.MinY < 59 || geo.MaxY > 71)
    TEST_FAILED("EPSG:3067 box: got " + str(geo));

  TEST_PASSED();
}

// ----------------------------------------------------------------------

void normalize()
{
  std::string str = "ÄÖå Helsinki";
  SmartMet::Engine::Gis::normalize_string(str);
  if (str != "aoa helsinki")
    TEST_FAILED("Expected 'aoa helsinki', got '" + str + "'");
  TEST_PASSED();
}

// ----------------------------------------------------------------------

// The polygon of a bounding box given as four numbers. The overload is ambiguous with the one with
// a default number of side points, hence it is called through a pointer.

void bbox2polygon()
{
  std::shared_ptr<OGRPolygon> (*make_polygon)(double, double, double, double) =
      &SmartMet::Engine::Gis::bbox2polygon;
  auto polygon = make_polygon(10, 50, 30, 70);
  OGREnvelope env;
  polygon->getEnvelope(&env);
  if (env.MinX != 10 || env.MinY != 50 || env.MaxX != 30 || env.MaxY != 70)
    TEST_FAILED("Expected the envelope 10,50,30,70, got " + std::to_string(env.MinX) + "," +
                std::to_string(env.MinY) + "," + std::to_string(env.MaxX) + "," +
                std::to_string(env.MaxY));
  if (polygon->get_Area() != 400)
    TEST_FAILED("Expected the area 400, got " + std::to_string(polygon->get_Area()));
  TEST_PASSED();
}

// ----------------------------------------------------------------------

// Test driver
class tests : public tframe::tests
{
  // Overridden message separator
  virtual const char* error_message_prefix() const { return "\n\t"; }
  // Main test suite
  void test()
  {
    TEST(projectedPreload);
    TEST(sqlInjectionRejected);
    TEST(getFeatures);
    TEST(getFeaturesWithoutGeometry);
    TEST(concurrentShapes);
    TEST(shapeRetries);
    TEST(getShape);
    TEST(concurrentFeatureBounds);
    TEST(featureBounds);
    TEST(getFeatureAttributes);
    TEST(minarea);
    TEST(populateGeometryStorage);
    TEST(getMetaDataWithoutSRID);
    TEST(getMetaDataTwice);
    TEST(getMetaDataProjected);
    TEST(geographicEnvelope);
    TEST(coverage);
    TEST(normalize);
    TEST(bbox2polygon);
  }
};  // class tests

}  // namespace Tests

int main(void)
{
  SmartMet::Spine::Options opts;
  opts.configfile = "cnf/reactor.conf";
  opts.parseConfig();

  SmartMet::Spine::Reactor reactor(opts);
  reactor.init();

  gengine = reactor.getEngine<SmartMet::Engine::Gis::Engine>("Gis", NULL);
  cout << endl
       << "Engine tester\n"
          "============="
       << endl;
  Tests::tests t;
  auto result = t.run();
  gengine.reset();
  return result;
}
