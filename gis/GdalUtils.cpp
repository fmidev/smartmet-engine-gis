#include "GdalUtils.h"
#include <gis/CoordinateTransformation.h>
#include <gis/SpatialReference.h>
#include <macgyver/Exception.h>
#include <newbase/NFmiPoint.h>
#include <newbase/NFmiRect.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <gdal_version.h>
#include <utility>

namespace SmartMet
{
namespace Engine
{
namespace Gis
{
namespace
{
// Is a pole strictly a point inside the envelope? In azimuthal and conical projections the
// pole can be in the middle of the data, and then it is not found by following the edge of
// the envelope. In cylindrical projections and in plain latitudes and longitudes the pole is
// a line (or cannot be projected at all): then the meridians do not meet, and the edge of the
// envelope is enough.

bool pole_inside(const Fmi::CoordinateTransformation &toNative,
                 const OGREnvelope &envelope,
                 double latitude)
{
  const double tolerance =
      1e-6 * std::max(envelope.MaxX - envelope.MinX, envelope.MaxY - envelope.MinY);

  double x0 = 0;
  double y0 = 0;
  const std::array<double, 4> longitudes{0.0, 90.0, 180.0, -90.0};
  for (std::size_t i = 0; i < longitudes.size(); i++)
  {
    double x = longitudes[i];
    double y = latitude;
    if (!toNative.transform(x, y) || !std::isfinite(x) || !std::isfinite(y))
      return false;
    if (i == 0)
    {
      x0 = x;
      y0 = y;
    }
    else if (std::hypot(x - x0, y - y0) > tolerance)
      return false;
  }

  return (x0 >= envelope.MinX && x0 <= envelope.MaxX && y0 >= envelope.MinY &&
          y0 <= envelope.MaxY);
}
}  // namespace

// ----------------------------------------------------------------------
/*!
 * \brief The WGS84 bounding box of a bounding box in another spatial reference
 *
 * Points along the whole edge of the box are converted, since in a projected system the
 * extreme longitudes and latitudes are usually not at the corners. A pole inside the box is
 * not on its edge: the box then reaches the pole and covers all longitudes.
 */
// ----------------------------------------------------------------------

bool geographicEnvelope(const OGREnvelope &envelope,
                        const Fmi::SpatialReference &source,
                        OGREnvelope &result)
{
  try
  {
    Fmi::SpatialReference wgs84("WGS84");
    Fmi::CoordinateTransformation transformation(source, wgs84);

    const int npoints = 100;  // per edge
    OGREnvelope geo;
    for (int i = 0; i <= npoints; i++)
    {
      const double fx = envelope.MinX + i * (envelope.MaxX - envelope.MinX) / npoints;
      const double fy = envelope.MinY + i * (envelope.MaxY - envelope.MinY) / npoints;
      const std::array<std::pair<double, double>, 4> points{
          {{fx, envelope.MinY}, {fx, envelope.MaxY}, {envelope.MinX, fy}, {envelope.MaxX, fy}}};
      for (auto [x, y] : points)
      {
        if (!transformation.transform(x, y))
          return false;
        geo.Merge(x, y);
      }
    }

    Fmi::CoordinateTransformation toNative(wgs84, source);
    const bool north = pole_inside(toNative, envelope, 90);
    const bool south = pole_inside(toNative, envelope, -90);
    if (north)
      geo.MaxY = 90;
    if (south)
      geo.MinY = -90;
    if (north || south)
    {
      geo.MinX = -180;
      geo.MaxX = 180;
    }

    result = geo;
    return true;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

std::shared_ptr<OGRPolygon> bbox2polygon(const NFmiRect &rect)
{
  try
  {
    OGRLinearRing boundary;
    boundary.addPoint(rect.Left(), rect.Bottom());
    boundary.addPoint(rect.Left(), rect.Top());
    boundary.addPoint(rect.Right(), rect.Top());
    boundary.addPoint(rect.Right(), rect.Bottom());
    boundary.closeRings();

    std::shared_ptr<OGRPolygon> result(new OGRPolygon);
    result->addRing(&boundary);

    return result;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

std::shared_ptr<OGRPolygon> bbox2polygon(double xmin, double ymin, double xmax, double ymax)
{
  try
  {
    OGRLinearRing boundary;
    boundary.addPoint(xmin, ymin);
    boundary.addPoint(xmin, ymax);
    boundary.addPoint(xmax, ymax);
    boundary.addPoint(xmax, ymin);
    boundary.closeRings();

    std::shared_ptr<OGRPolygon> result(new OGRPolygon);
    result->addRing(&boundary);

    return result;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

std::shared_ptr<OGRPolygon> bbox2polygon(
    double xmin, double ymin, double xmax, double ymax, int num_side_points)
{
  try
  {
    double xstep = (xmax - xmin) / (num_side_points - 1);
    double ystep = (ymax - ymin) / (num_side_points - 1);

    OGRLinearRing boundary;

    for (int i = 0; i < num_side_points; i++)
      boundary.addPoint(xmin, ymin + i * ystep);

    for (int i = 1; i < num_side_points; i++)
      boundary.addPoint(xmin + i * xstep, ymax);

    for (int i = 1; i < num_side_points; i++)
      boundary.addPoint(xmax, ymax - i * ystep);

    for (int i = 1; i < num_side_points; i++)
      boundary.addPoint(xmax - i * xstep, ymin);

    boundary.closeRings();

    std::shared_ptr<OGRPolygon> result(new OGRPolygon);
    result->addRing(&boundary);

    return result;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

std::string WKT(const OGRGeometry &geometry)
{
  try
  {
    char *wkt = nullptr;
    geometry.exportToWkt(&wkt);
    std::string result = wkt;
#if GDAL_VERSION_MAJOR < 2
    OGRFree(wkt);
#else
    CPLFree(wkt);
#endif
    return result;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}

GeometryConv::GeometryConv(boost::function1<NFmiPoint, NFmiPoint> theConv)
    : conv(std::move(theConv))
{
}

GeometryConv::~GeometryConv() = default;

#if GDAL_VERSION_MAJOR > 3 || (GDAL_VERSION_MAJOR == 3 && GDAL_VERSION_MINOR >= 1)
OGRCoordinateTransformation *GeometryConv::Clone() const
{
  throw Fmi::Exception(BCP, "Attempt to clone GeometryConv");
}
#endif

#if GDAL_VERSION_MAJOR < 3
// BUG?? nCount is unused
int GeometryConv::Transform(int /* nCount */, double *x, double *y, double *z)
{
  try
  {
    NFmiPoint src(*x, *y);
    NFmiPoint dest = conv(src);
    *x = dest.X();
    *y = dest.Y();
    if (z)
      *z = 0.0;
    return TRUE;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
#endif

#if GDAL_VERSION_MAJOR >= 3
int GeometryConv::Transform(GeometryConv::SizeType nCount, double *x, double *y, double *z, double *t, int *pabSuccess)
{
  try
  {
    (void)t;
    for (GeometryConv::SizeType i = 0; i < nCount; i++)
    {
      NFmiPoint src(x[i], y[i]);
      NFmiPoint dest = conv(src);
      x[i] = dest.X();
      y[i] = dest.Y();
      if (z)
        z[i] = 0.0;
      if (pabSuccess != nullptr)
        pabSuccess[i] = TRUE;
    }
    return TRUE;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
#endif

#if GDAL_VERSION_MAJOR < 3
int GeometryConv::TransformEx(int nCount, double *x, double *y, double *z, int *pabSuccess)
{
  try
  {
    for (int i = 0; i < nCount; i++)
    {
      NFmiPoint src(x[i], y[i]);
      NFmiPoint dest = conv(src);
      x[i] = dest.X();
      y[i] = dest.Y();
      if (z)
        z[i] = 0.0;
      if (pabSuccess != nullptr)
        pabSuccess[i] = TRUE;
    }
    return TRUE;
  }
  catch (...)
  {
    throw Fmi::Exception::Trace(BCP, "Operation failed!");
  }
}
#endif

#if GDAL_VERSION_MAJOR > 3 || (GDAL_VERSION_MAJOR == 3 && GDAL_VERSION_MINOR >= 3)
int GeometryConv::TransformWithErrorCodes(GeometryConv::SizeType /* nCount*/,
                                          double * /* x */,
                                          double * /* y */,
                                          double * /* z */,
                                          double * /* t */,
                                          int * /* panErrorCodes */)
{
  throw Fmi::Exception(BCP, "Attempt to call GeometryConv::TransformWithErrorCodes");
}

OGRCoordinateTransformation *GeometryConv::GetInverse() const
{
  throw Fmi::Exception(BCP, "Attempt to call GeometryConv::GetInverse");
}
#endif

}  // namespace Gis
}  // namespace Engine
}  // namespace SmartMet
