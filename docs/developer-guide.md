# GIS engine developer guide

This guide is for developers who change `smartmet-engine-gis`, or use it from a plugin.
The engine gives plugins shared access to map geometries in PostGIS (coastlines, borders,
areas, the geometries of named locations), the CRS registry, and metadata of PostGIS
tables, with caches. The geometry and projection code itself is in the
[gis library](https://github.com/fmidev/smartmet-library-gis) (`Fmi::PostGIS`,
`Fmi::OGR`, `Fmi::SpatialReference`, …).

[CLAUDE.md](../CLAUDE.md) has the architecture summary.

## Contents

1. [Building and testing](#1-building-and-testing)
2. [The API](#2-the-api)
3. [Caches](#3-caches)
4. [Configuration](#4-configuration)
5. [Compatibility](#5-compatibility)
6. [Known pitfalls](#6-known-pitfalls)

---

## 1. Building and testing

```bash
make
make test     # tframe tests; need the PostGIS test database (test/cnf/gis.conf.in)
cd test && make EngineTest && ./EngineTest
```

The test boots a `Spine::Reactor` with the local `gis.so` and queries the database. CI
creates a local test database; locally the configuration points at `smartmet-test:5444`.

## 2. The API

| Call | Returns |
|------|---------|
| `getCRSRegistry()` | The shared `Spine::CRSRegistry` (CRS names and EPSG codes → spatial references and their attributes), loaded from `crsDefinitionDir`. Used by the OGC plugins. |
| `getShapeCandidates(shape, box)` | A private collection of potential matches in source order. The caller performs exact clipping. |
| `getShape(sr, options)` | One geometry: a geometry collection of the selected rows, transformed to `sr` (or left in the data's CRS with `nullptr`) and simplified as described below. |
| `getFeatures([sr,] options)` | The selected rows as features, with the requested attribute fields. |
| `getMetaData(options)` | Bounding box and time steps of a PostGIS table, with configured overrides (the WMS plugin's PostGIS layers use it for their capabilities). |
| `populateGeometryStorage(identifiers, storage)` | Loads named geometries (points, lines, polygons) from several PostGIS sources into a `GeometryStorage`, with SVG and OGR forms. The timeseries, edr and textgen plugins use it for named areas and paths that are not geonames places. |
| `getCacheStats()` | Statistics of engine and GIS library caches. |

`MapOptions` selects the data: `pgname` (which configured connection), `schema`, `table`,
`fieldnames`, an optional `where` clause, and the simplification settings. `getShape()`
applies them in this order: the `amalgamator` (the gis library's merging of nearby
polygons; `minarea` is passed to it as a total area filter), `minarea` (drop polygons
smaller than this in km²), `mindistance` (topology preserving simplification, in km) and
the `simplifier` (the gis library's line simplification, tolerances in CRS units).
`getFeatures()` applies the same steps to each feature except the amalgamator, which
would merge the features and lose their attributes. All of them are part of the cache
keys.

`Normalize` normalises names for the geometry storage lookups.

## 3. Caches

| Cache | Key | Content |
|-------|-----|---------|
| Geometry | connection, schema, table, field names, where, CRS WKT, simplification | `getShape()` results |
| Features | the same | `getFeatures()` results |
| Envelope | hash of the table and options | Table extents for metadata |
| Feature bounds | Identity of the projected, simplified shape | Envelopes of individual polygons and lines |

`cache.max_size` sizes the first three caches. The caches never expire by time: geometries changed in the
database are seen only after the entries are evicted or the server restarts.

### Tile selection

Pass a shared, immutable `getShape()` result and a rectangle in its projected
coordinates to `getShapeCandidates()`. The method copies possible matches,
including members that touch a box edge. It preserves holes within their polygon.
The caller can change the copied geometries. Handle world wrapping separately
when a feature outside the box could reappear on the other side of the map.

The engine reports `Gis::feature_bounds` in its cache statistics. This cache has
16 slots and stores at most 16,384 envelopes per map. Further members are tested
directly. The retained rectangle payload is at most 8 MiB with four doubles per
rectangle. Weak references prevent cached envelopes from keeping maps alive.
A replacement shape requires new bounds even if its address is reused. Concurrent
readers share one initialization per resident entry. The first caller builds
the bounds while selecting its own features. Other callers use the completed
bounds for their own boxes. A failed initialization can be retried. Cache
statistics count lookups, including a recheck before publishing a cold entry.
An entry hit can still wait for initialization.

### Concurrent map requests

When several tiles request the same uncached shape, the first caller reads it
from PostGIS. Other callers wait for that result. Different simplifications
share the source geometry and each distinct simplification runs once. Unrelated
keys can load in parallel. Cache hits bypass the pending requests entirely.

The initiating thread runs the shared work synchronously. A client disconnect
cannot cancel work needed by other requests. Waiting callers check their own
cancellation at most 25 ms apart. The initiating caller checks again after it
publishes the result. Database connection and statement timeouts still need
to bound a stalled query. Empty results and failures are shared with current
waiters only. A later request retries the load.

Treat returned geometries as read-only. This coordination applies to
`getShape()` only. It adds no worker threads or configuration options.

## 4. Configuration

| Key | Meaning |
|-----|---------|
| `postgis` | Default connection (`host`, `port`, `database`, `username`, `password`, `encoding`, all required), and optional named sub-groups for more databases, selected with `MapOptions::pgname`. |
| `crsDefinitionDir` | Directory of CRS definition files (relative to the configuration file allowed). EPSG definitions themselves come from PROJ's `proj.db`. |
| `cache.max_size` | Cache entries, required. Applies to geometry, features and table envelopes. |
| `cache.preload` | Optional list of projected maps to load during GIS initialization. |
| `gdal` | Key-value pairs passed to `CPLSetConfigOption`. |
| `info` | Per schema/table overrides of `bbox` (W, E, S, N) and `timestep` (ISO duration) for `getMetaData()`. |
| `default_epsg` | SRID for geometries that have none. |
| `quiet` | Suppress warnings (default true). |

### Preloading projected maps

Add only frequently requested maps to the existing cache group. Omitting
`preload` or using an empty list leaves loading entirely on demand.

```libconfig
cache = {
  max_size = 100;
  preload = (
    { schema = "natural_earth"; table = "admin_0_countries";
      where = "1=1"; crs = "EPSG:3857"; }
  );
};
```

Each entry needs a schema, table and CRS. Repeat an entry with another CRS
to prepare a second projection. Optional `pgname` selects a configured
database. Optional `where` is trusted server-side SQL. Match the database,
filter text and projected CRS of the actual request. Omitting the filter
and specifying `1=1` produce different keys.

The list length cannot exceed `cache.max_size`. Entries use the ordinary
geometry cache and can be evicted. A duplicate reuses a successful load.
Only the projected base shape is prepared. Simplifications, feature bounds
and tile clipping remain on demand. No forecast data is loaded by this option.

Each process loads entries sequentially before GIS is ready. Allow for
database timeouts, concurrent replica starts and resident geometry memory.
The cache limits entries, not bytes. Configuration structure errors prevent
startup. An empty result or failed load logs a warning and leaves subsequent
requests free to retry. Existing cache expiry rules apply to database changes.

`GdalUtils.h` compiles different code for different GDAL versions (`GDAL_VERSION_ID`);
keep it working for all GDAL versions the spec file allows.

## 5. Compatibility

The API is non-virtual. `MapOptions`, `MetaDataQueryOptions` and `GeometryStorage` are
built or read by plugins, so changing their layout requires rebuilding the plugins
(wms, timeseries, edr, …) together with the engine.

## 6. Known pitfalls

* **No time-based expiry** (§3): database edits need a restart (or a cache flush) to show.
* **`where` is inserted into SQL as is.** It comes from product and plugin configuration,
  never from request parameters; keep it that way.
* **CRS objects are shared.** Spatial references from the registry or the gis library's
  factory must not be modified in place: concurrent users of a shared
  `OGRSpatialReference` corrupt each other. Clone before changing.
