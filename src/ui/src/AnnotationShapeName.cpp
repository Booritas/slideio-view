#include "slideio/viewer/ui/AnnotationShapeName.h"

#include <QCoreApplication>

#include <variant>

namespace slideio::viewer::ui
{

namespace
{

QString rectangleName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Rectangle");
}

QString ellipseName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Ellipse");
}

QString polygonName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Polygon");
}

QString freehandLineName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Freehand Line");
}

QString pointName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Point");
}

QString arrowName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Arrow");
}

QString textName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Text");
}

QString rulerName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Ruler");
}

QString angleName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Angle");
}

QString regionName()
{
    return QCoreApplication::translate("AnnotationShapeName", "Region");
}

struct ShapeNameVisitor
{
    QString operator()(const core::RectangleGeometry&) const
    {
        return rectangleName();
    }

    QString operator()(const core::EllipseGeometry&) const
    {
        return ellipseName();
    }

    QString operator()(const core::PolygonGeometry& polygon) const
    {
        // One geometry, two shapes: the flag is the only difference, and the
        // user's word for them is not the same.
        return polygon.closed ? polygonName() : freehandLineName();
    }

    QString operator()(const core::PointGeometry&) const
    {
        return pointName();
    }

    QString operator()(const core::ArrowGeometry&) const
    {
        return arrowName();
    }

    QString operator()(const core::TextGeometry&) const
    {
        return textName();
    }

    QString operator()(const core::RulerGeometry&) const
    {
        return rulerName();
    }

    QString operator()(const core::AngleGeometry&) const
    {
        return angleName();
    }

    QString operator()(const core::RegionGeometry&) const
    {
        return regionName();
    }
};

} // namespace

QString shapeName(const core::Annotation& annotation)
{
    return std::visit(ShapeNameVisitor{}, annotation.geometry());
}

QString shapeTypeName(core::AnnotationType type)
{
    switch (type) {
    case core::AnnotationType::Rectangle:
        return rectangleName();
    case core::AnnotationType::Ellipse:
        return ellipseName();
    case core::AnnotationType::Polygon:
        return polygonName();
    case core::AnnotationType::Polyline:
        return freehandLineName();
    case core::AnnotationType::Point:
        return pointName();
    case core::AnnotationType::Arrow:
        return arrowName();
    case core::AnnotationType::Text:
        return textName();
    case core::AnnotationType::Ruler:
        return rulerName();
    case core::AnnotationType::Angle:
        return angleName();
    case core::AnnotationType::Region:
        return regionName();
    }
    return QString();
}

} // namespace slideio::viewer::ui
