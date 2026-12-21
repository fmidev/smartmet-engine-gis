// ======================================================================

#pragma once

#include "MapOptions.h"
#include <gis/BBox.h>
#include <vector>
#include <macgyver/DateTime.h>
#include <spine/CRSRegistry.h>
#include <libconfig.h++>
#include <map>
#include <optional>
#include <string>

namespace SmartMet
{
namespace Engine
{
namespace Gis
{
// postgis settings
struct postgis_connection_info
{
  int port = 0;
  std::string host;
  std::string database;
  std::string username;
  std::string password;
  std::string encoding;
};

class Config
{
 public:
  ~Config() = default;
  explicit Config(std::string theFileName);

  Config() = delete;
  Config(const Config& other) = delete;
  Config& operator=(const Config& other) = delete;
  Config(Config&& other) = delete;
  Config& operator=(Config&& other) = delete;

  // return the CRS registry
  Spine::CRSRegistry& getCRSRegistry();

  const postgis_connection_info& getPostGISConnectionInfo(const std::string& thePGName) const;

  struct Preload
  {
    MapOptions map;
    std::string crs;
  };
  const std::vector<Preload>& getPreloads() const { return itsPreloads; }
  int getMaxCacheSize() const { return itsMaxCacheSize; }

  std::optional<int> getDefaultEPSG() const;
  std::optional<Fmi::BBox> getTableBBox(const std::string& theSchema,
                                          const std::string& theTable) const;
  std::optional<Fmi::TimeDuration> getTableTimeStep(
      const std::string& theSchema, const std::string& theTable) const;

  bool quiet() const;

 private:
  void read_crs_settings();
  void require_postgis_settings() const;
  void read_postgis_settings();
  void read_postgis_info();
  void read_cache_settings();
  void read_gdal_settings();
  void read_bbox_settings();
  Fmi::BBox read_bbox(const libconfig::Setting& theSetting) const;

  libconfig::Config itsConfig;
  std::string itsFileName;
  Spine::CRSRegistry itsCRSRegistry;

  // PostGIS settings
  postgis_connection_info itsDefaultConnectionInfo;
  std::map<std::string, postgis_connection_info> itsConnectionInfo;

  // cache settings
  std::vector<Preload> itsPreloads;
  int itsMaxCacheSize = 0;

  // Default EPSG for PostGIS geometries which have no SRID
  std::optional<int> itsDefaultEPSG;

  // Quiet mode
  bool itsQuiet = true;

  // Precomputed/fixed PostGIS information
  using PostGisBBoxMap = std::map<std::string, Fmi::BBox>;
  PostGisBBoxMap itsPostGisBBoxMap;

  using PostGisTimeStepMap = std::map<std::string, Fmi::TimeDuration>;
  PostGisTimeStepMap itsPostGisTimeStepMap;
};

}  // namespace Gis
}  // namespace Engine
}  // namespace SmartMet
