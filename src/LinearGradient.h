// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@quantumproductions.info>

#pragma once

#include <QColor>
#include <QDataStream>
#include <QMetaType>
#include <QPair>
#include <QPointF>
#include <QSizeF>
#include <QString>
#include <QVector>

#include "Color.h"
#include "union_export.h"

namespace Union
{
class LinearGradient;
}

UNION_EXPORT QDataStream &operator<<(QDataStream &stream, const Union::LinearGradient &gradient);
UNION_EXPORT QDataStream &operator>>(QDataStream &stream, Union::LinearGradient &gradient);

namespace Union
{

/*!
 * \class Union::LinearGradient
 * \inmodule core
 * \ingroup core-classes
 *
 * \brief A linear gradient described by an angle and a list of color stops.
 *
 * The angle follows the CSS convention: 0deg points to the top of the element,
 * 90deg points to the right, 180deg points to the bottom and 270deg points to
 * the left. Stops are ordered from the start of the gradient line to its end
 * and carry positions in the range 0..1.
 */
class UNION_EXPORT LinearGradient
{
public:
    /*!
     * \brief A single color stop of a gradient.
     */
    struct Stop {
        Stop();
        Stop(const Color &color, qreal position);
        bool operator==(const Stop &other) const;

        Color color;
        qreal position = 0.0;
    };

    LinearGradient();
    LinearGradient(const LinearGradient &other);
    LinearGradient(LinearGradient &&other);
    LinearGradient &operator=(const LinearGradient &other);
    LinearGradient &operator=(LinearGradient &&other);
    bool operator==(const LinearGradient &other) const;

    /*!
     * Returns if this gradient has any usable data.
     */
    bool isValid() const;

    /*!
     * Returns the angle of the gradient in degrees, following the CSS convention.
     */
    qreal angle() const;
    void setAngle(qreal angle);

    /*!
     * Returns the color stops of the gradient.
     */
    const QVector<Stop> &stops() const;
    void setStops(const QVector<Stop> &stops);

    /*!
     * Returns the direction vector of the gradient in screen coordinates
     * (y pointing down), normalized to unit length.
     */
    QPointF direction() const;

    /*!
     * Returns the start and end points of the gradient line for a rectangle
     * of the given size. The line always spans the full rectangle, so the
     * first stop is at the start point and the last stop at the end point.
     */
    QPair<QPointF, QPointF> lineForSize(const QSizeF &size) const;

    /*!
     * Returns a string representation of this gradient.
     */
    QString toString() const;

    friend QDataStream & ::operator<<(QDataStream &stream, const Union::LinearGradient &gradient);
    friend QDataStream & ::operator>>(QDataStream &stream, Union::LinearGradient &gradient);

private:
    qreal m_angle = 0.0;
    QVector<Stop> m_stops;
};

}

UNION_EXPORT QDebug &operator<<(QDebug &stream, const Union::LinearGradient &gradient);

Q_DECLARE_TYPEINFO(Union::LinearGradient, Q_RELOCATABLE_TYPE);
Q_DECLARE_METATYPE(Union::LinearGradient)
