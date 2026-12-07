// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@quantumproductions.info>

#include "LinearGradient.h"

#include <QtMath>

using namespace Qt::StringLiterals;

Union::LinearGradient::Stop::Stop()
    = default;

Union::LinearGradient::Stop::Stop(const Color &color, qreal position)
    : color(color)
    , position(position)
{
}

bool Union::LinearGradient::Stop::operator==(const Stop &other) const
{
    return color == other.color && qFuzzyCompare(position + 1.0, other.position + 1.0);
}

Union::LinearGradient::LinearGradient()
    = default;

Union::LinearGradient::LinearGradient(const LinearGradient &other)
    = default;

Union::LinearGradient::LinearGradient(LinearGradient &&other)
    = default;

Union::LinearGradient &Union::LinearGradient::operator=(const LinearGradient &other)
    = default;

Union::LinearGradient &Union::LinearGradient::operator=(LinearGradient &&other)
    = default;

bool Union::LinearGradient::operator==(const LinearGradient &other) const
{
    return qFuzzyCompare(m_angle + 1.0, other.m_angle + 1.0) && m_stops == other.m_stops;
}

bool Union::LinearGradient::isValid() const
{
    return m_stops.size() >= 2;
}

qreal Union::LinearGradient::angle() const
{
    return m_angle;
}

void Union::LinearGradient::setAngle(qreal angle)
{
    m_angle = angle;
}

const QVector<Union::LinearGradient::Stop> &Union::LinearGradient::stops() const
{
    return m_stops;
}

void Union::LinearGradient::setStops(const QVector<Stop> &stops)
{
    m_stops = stops;
}

QPointF Union::LinearGradient::direction() const
{
    const qreal radians = qDegreesToRadians(m_angle);
    // CSS angles start at the top and increase clockwise, in screen
    // coordinates where y points down.
    return QPointF(std::sin(radians), -std::cos(radians));
}

QPair<QPointF, QPointF> Union::LinearGradient::lineForSize(const QSizeF &size) const
{
    const QPointF center(size.width() / 2.0, size.height() / 2.0);
    const QPointF direction = this->direction();
    // Half the length of the gradient line needed to span the full rectangle.
    const qreal half = qAbs(size.width() / 2.0 * direction.x()) + qAbs(size.height() / 2.0 * direction.y());
    const QPointF start = center - direction * half;
    const QPointF end = center + direction * half;
    return {start, end};
}

QString Union::LinearGradient::toString() const
{
    if (!isValid()) {
        return u"(invalid)"_s;
    }

    QString result = u"LinearGradient("_s;
    result += QString::number(m_angle) + u"deg,"_s;
    for (const auto &stop : m_stops) {
        result += u" "_s + stop.color.toString() + u" "_s + QString::number(stop.position * 100.0) + u"%"_s;
    }
    result += u")"_s;
    return result;
}

QDebug operator<<(QDebug debug, const Union::LinearGradient &gradient)
{
    QDebugStateSaver saver(debug);
    debug.nospace() << qPrintable(gradient.toString());
    return debug;
}

QDataStream &operator<<(QDataStream &stream, const Union::LinearGradient &gradient)
{
    stream << gradient.m_angle;
    const auto &stops = gradient.m_stops;
    stream << stops.size();
    for (const auto &stop : stops) {
        stream << stop.color;
        stream << stop.position;
    }
    return stream;
}

QDataStream &operator>>(QDataStream &stream, Union::LinearGradient &gradient)
{
    gradient = Union::LinearGradient();
    stream >> gradient.m_angle;
    // The writer streams the stop count as a qsizetype (QVector::size()), so
    // read it back with the same type to keep the stream in sync.
    qsizetype stopCount = 0;
    stream >> stopCount;
    if (stopCount < 0) {
        return stream;
    }
    gradient.m_stops.clear();
    gradient.m_stops.reserve(stopCount);
    for (qsizetype i = 0; i < stopCount; ++i) {
        Union::LinearGradient::Stop stop;
        stream >> stop.color;
        stream >> stop.position;

        if (stream.status() != QDataStream::Status::Ok) {
            return stream;
        }

        gradient.m_stops.append(stop);
    }
    return stream;
}
