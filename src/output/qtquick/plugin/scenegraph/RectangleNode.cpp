// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2026 Arjen Hiemstra <ahiemstra@heimr.nl>

#include "RectangleNode.h"

#include <cmath>

#include <QPainter>

#include "UniformDataStream.h"

using namespace Union;
using namespace Union::Properties;
using namespace Qt::StringLiterals;

RectangleNode::RectangleNode()
{
}

void RectangleNode::setColor(const QColor &color)
{
    if (color == m_color) {
        return;
    }

    m_color = color;
    m_changed = true;
}

void RectangleNode::setRadius(QVector4D radius)
{
    if (radius == m_radius) {
        return;
    }

    m_radius = radius;
    m_changed = true;
}

void RectangleNode::setImage(Union::Properties::ImagePropertyGroup *image)
{
    if (image == m_image) {
        return;
    }

    m_image = image;
    m_changed = true;
}

void RectangleNode::setGradient(std::optional<Union::LinearGradient> gradient)
{
    if (gradient == m_gradient) {
        return;
    }

    m_gradient = std::move(gradient);
    m_gradientImage = QImage{};
    m_gradientImageSize = QSize{};
    m_changed = true;
}

void RectangleNode::setWindow(QQuickWindow *window)
{
    if (window == m_window) {
        return;
    }

    m_window = window;
    m_changed = true;
}

void RectangleNode::update()
{
    if (!m_changed) {
        return;
    }

    auto shaderName = u"rectangle"_s;

    auto maskColor = QColor(Qt::GlobalColor::transparent);
    auto hasImage = false;
    if (m_image && !m_image->isEmpty()) {
        auto source = m_image->source();
        if (source.has_value()) {
            if (m_image->flags().has_value()) {
                if (m_image->flags().value().testFlag(ImageFlag::Mask)) {
                    shaderName += u"-mask"_s;
                } else if (m_image->flags().value().testFlag(ImageFlag::InvertedMask)) {
                    shaderName += u"-invertedmask"_s;
                } else {
                    shaderName += u"-texture"_s;
                }
                maskColor = m_image->maskColor().value_or(Color{}).toQColor();
            } else {
                shaderName += u"-texture"_s;
            }
            hasImage = true;
        }
    }
    auto hasGradient = !hasImage && m_gradient.has_value() && m_gradient->isValid();
    if (hasGradient) {
        shaderName += u"-texture"_s;
    }

    setShader(shaderName);
    setUniformBufferComponents(32);
    setUvChannels(2);

    auto r = rect();

    auto aspect = r.width() > r.height() ? QVector2D{float(r.width() / r.height()), 1.0} : QVector2D{1.0, float(r.height() / r.width())};
    auto minDimension = std::max(float(std::min(r.width(), r.height())), 0.0001f);

    UniformDataStream stream(uniformData());
    stream << UniformDataStream::Placeholder::ModelViewProjectionMatrix // matrix
           << UniformDataStream::Placeholder::Opacity // opacity
           << aspect // aspect
           << ShaderNode::toPremultiplied(m_color) // color
           << ShaderNode::toPremultiplied(maskColor) // maskColor
           << m_radius / minDimension; // radius

    if (hasImage) {
        setTexture(1, 1, m_image->source().value(), m_window, r.size(), TextureFlag::TextureCanUseAtlas);
    } else if (hasGradient) {
        setTexture(1, 1, gradientImage(r.size()), m_window, TextureFlag::TextureCanUseAtlas);
    }

    markDirty(QSGNode::DirtyMaterial);

    ShaderNode::update();
}

QImage RectangleNode::gradientImage(const QSizeF &size)
{
    const auto dpr = m_window ? m_window->devicePixelRatio() : 1.0;
    const auto pixelSize = QSize{qMax(1, int(std::ceil(size.width() * dpr))), qMax(1, int(std::ceil(size.height() * dpr)))};

    if (m_gradientImage.isNull() || m_gradientImageSize != pixelSize) {
        // Render the gradient using the same geometry as the CSS
        // linear-gradient() definition so that both outputs agree. The
        // premultiplied alpha format keeps translucent stops intact so the
        // texture shader can blend them over the background color.
        QImage image(pixelSize, QImage::Format_ARGB32_Premultiplied);
        image.setDevicePixelRatio(dpr);

        QPainter painter(&image);
        const auto [start, end] = m_gradient->lineForSize(size);
        QLinearGradient linearGradient(start, end);
        for (const auto &stop : m_gradient->stops()) {
            linearGradient.setColorAt(stop.position, stop.color.toQColor());
        }
        painter.fillRect(QRectF(QPointF{}, size), linearGradient);

        m_gradientImage = image;
        m_gradientImageSize = pixelSize;
    }

    return m_gradientImage;
}
