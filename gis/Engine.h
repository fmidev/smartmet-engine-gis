// ======================================================================

#pragma once

#include "Config.h"
#include "GeometryStorage.h"
#include "MetaData.h"
#include <gis/Box.h>
#include <gis/SpatialReference.h>
#include <gis/Types.h>
#include <macgyver/Cache.h>
#include <macgyver/CacheStats.h>
#include <spine/SmartMetEngine.h>
#include <cstddef>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <ogr_geometry.h>
#include <string>

namespace SmartMet::Engine::Gis
{
struct MapOptions;
}  // namespace SmartMet::Engine::Gis
namespace SmartMet::Spine
{
class CRSRegistry;
}  // namespace SmartMet::Spine

namespace SmartMet
{
namespace Engine
{
namespace Gis
{
using Spine::CRSRegistry;

class Engine : public SmartMet::Spine::SmartMetEngine
{
 public:
  // constructor is available only with a libconfig configuration file

  Engine() = delete;
  explicit Engine(std::string theFileName);

  // return the CRS registry
  Spine::CRSRegistry& getCRSRegistry();

  // fetch a shape

  OGRGeometryPtr getShape(const Fmi::SpatialReference* theSR, const MapOptions& theOptions) const;

  // Copy candidate features in source order without clipping. Pass an
  // immutable getShape result and a box in the same projected coordinates.
  // Handle world wrapping before calling. The caller owns the mutable copy.
  OGRGeometryPtr getShapeCandidates(const OGRGeometryPtr& shape, const Fmi::Box& clipBox) const;

  Fmi::Features getFeatures(const MapOptions& theOptions) const;
  Fmi::Features getFeatures(const Fmi::SpatialReference& theSR, const MapOptions& theOptions) const;

  MetaData getMetaData(const MetaDataQueryOptions& theOptions) const;

  void populateGeometryStorage(const PostGISIdentifierVector& thePostGISIdentifiers,
                               GeometryStorage& theGeometryStorage) const;

 protected:
  void init() override;
  void shutdown() override;

 private:
  Fmi::Features getFeatures(const Fmi::SpatialReference* theSR, const MapOptions& theOptions) const;

  OGREnvelope getTableEnvelope(const GDALDataPtr& connection,
                               const std::string& schema,
                               const std::string& table,
                               const std::string& geometry_column,
                               bool quiet) const;

  Fmi::Cache::CacheStatistics getCacheStats() const override;

  std::string itsConfigFile;
  std::unique_ptr<Config> itsConfig;  // ptr for delayed initialization

  // Cached contents
  using GeometryCache = Fmi::Cache::Cache<std::string, OGRGeometryPtr>;
  mutable GeometryCache itsCache;

  // cache for geometries with attributes
  using FeaturesCache = Fmi::Cache::Cache<std::string, Fmi::Features>;
  mutable FeaturesCache itsFeaturesCache;

  // cache for envelopes
  using EnvelopeCache = Fmi::Cache::Cache<std::size_t, OGREnvelope>;
  mutable EnvelopeCache itsEnvelopeCache;

  // Only unfinished loads live here. Completed shapes belong to itsCache.
  mutable std::mutex itsShapeMutex;
  mutable std::map<std::string, std::shared_future<OGRGeometryPtr>> itsShapeLoads;

  template <typename Loader>
  OGRGeometryPtr cachedShape(const std::string& key, Loader load) const;

  struct MapBounds;
  using Bounds = std::shared_ptr<const MapBounds>;
  mutable Fmi::Cache::Cache<const OGRGeometry*, Bounds> itsMapBounds{16};
};  // class Engine

}  // namespace Gis
}  // namespace Engine
}  // namespace SmartMet

// ======================================================================
