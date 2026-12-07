// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL
// SPDX-FileCopyrightText: 2025 Arjen Hiemstra <ahiemstra@heimr.nl>

#include "CssLoader.h"

#include <QFile>
#include <QGuiApplication>
#include <QMetaEnum>
#include <QRegularExpression>
#include <QStandardPaths>

#include <QtMath>

#include <set>

#include <Color.h>
#include <Style.h>
#include <StyleRule.h>

#include <CssParser.h>

#include "CssHelpers.h"
#include "CssTypes.h"

#include "css_logging.h"

using namespace Qt::StringLiterals;
using namespace std::string_literals;
using namespace CssInput;

namespace fs = std::filesystem;

bool matches_keyword(const cssparser::Value &value, const QString &keyword)
{
    if (value.type() != cssparser::Value::Type::String) {
        return false;
    }

    auto string = QString::fromStdString(value.get<std::string>());
    return string.compare(keyword, Qt::CaseInsensitive) == 0;
}

QString readCssFile(const fs::path &path)
{
    QFile file(QString::fromStdString(path.string()));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        qCWarning(UNION_CSS) << "Could not open CSS file" << QString::fromStdString(path.string());
        return {};
    }

    return QString::fromUtf8(file.readAll());
}

// Collects the transitive @import closure of \a entry in parse order, that is
// with the imported files before the importing file, matching the cascade
// order the CSS parser uses.
void collectCssImports(const fs::path &entry, std::set<fs::path> &seen, QStringList &ordered)
{
    if (!seen.insert(entry).second) {
        return;
    }
    ordered.append(QString::fromStdString(entry.string()));

    static const QRegularExpression importRe(u"@import\\s+['\"]([^'\"]+)['\"]\\s*;"_s);
    auto match = importRe.globalMatch(readCssFile(entry));
    while (match.hasNext()) {
        const auto imported = entry.parent_path() / fs::path(match.next().captured(1).toStdString());
        collectCssImports(fs::weakly_canonical(imported), seen, ordered);
    }
}

// The CSS parser cannot tokenize linear-gradient() values, so replace every
// gradient value on a background or background-image property with a url()
// sentinel that the parser accepts, remembering the raw arguments per id.
QString preprocessLinearGradients(const QString &css, std::map<int, std::string> &arguments)
{
    static const QRegularExpression gradientRe(
        u"(?<![-\\w])background(?:-image)?\\s*:\\s*(linear-gradient)\\s*\\("_s,
        QRegularExpression::CaseInsensitiveOption);

    QString result;
    int lastEnd = 0;
    int offset = 0;
    while (true) {
        const QRegularExpressionMatch match = gradientRe.match(css, offset);
        if (!match.hasMatch()) {
            break;
        }

        // Find the parenthesis that closes the argument list, skipping quoted
        // strings so that parentheses inside string values are not counted.
        const int openParen = match.capturedEnd(0) - 1;
        int depth = 0;
        int closeParen = -1;
        bool inString = false;
        QChar quote;
        for (int i = openParen; i < css.size(); ++i) {
            const QChar c = css.at(i);
            if (inString) {
                if (c == quote) {
                    inString = false;
                }
                continue;
            }
            if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
                inString = true;
                quote = c;
            } else if (c == QLatin1Char('(')) {
                ++depth;
            } else if (c == QLatin1Char(')')) {
                --depth;
                if (depth == 0) {
                    closeParen = i;
                    break;
                }
            }
        }

        if (closeParen < 0) {
            qCWarning(UNION_CSS) << "Unbalanced parentheses in linear-gradient() value, line" << css.left(openParen).count(QLatin1Char('\n')) + 1;
            offset = openParen + 1;
            continue;
        }

        const int id = arguments.size();
        arguments[id] = css.mid(openParen + 1, closeParen - openParen - 1).trimmed().toStdString();

        result += css.mid(lastEnd, match.capturedStart(1) - lastEnd);
        result += u"url(union-internal-linear-gradient-"_s + QString::number(id) + u")"_s;
        lastEnd = closeParen + 1;
        offset = closeParen + 1;
    }
    result += css.mid(lastEnd);

    return result;
}

// Returns the index of the closing brace matching the opening brace at
// \a open, skipping quoted strings and comments, or -1 if unbalanced.
int matchingBrace(const QString &css, int open, int end)
{
    int depth = 0;
    for (int i = open; i < end; ++i) {
        const QChar c = css.at(i);
        if (c == QLatin1Char('/')) {
            const int close = css.indexOf(u"*/"_s, i + 2);
            i = close < 0 ? end : close + 1;
            continue;
        }
        if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QChar quote = c;
            ++i;
            while (i < end && css.at(i) != quote) {
                if (css.at(i) == QLatin1Char('\\')) {
                    ++i;
                }
                ++i;
            }
            continue;
        }
        if (c == QLatin1Char('{')) {
            ++depth;
            if (depth > 1) {
                // The inner block can contain braces of its own; skip it.
                const int innerClose = matchingBrace(css, i, end);
                if (innerClose < 0) {
                    return -1;
                }
                i = innerClose;
                continue;
            }
        } else if (c == QLatin1Char('}')) {
            --depth;
            if (depth == 0) {
                return i;
            }
        }
    }
    return -1;
}

// Collects every declaration block within [start, end) whose selector list
// contains :root, recursing into at-rule bodies (such as @media).
void collectRootBlocks(const QString &css, int start, int end, QStringList &blocks)
{
    int pos = start;
    while (pos < end) {
        const QChar c = css.at(pos);
        if (c == QLatin1Char('/')) {
            const int close = css.indexOf(u"*/"_s, pos + 2);
            pos = close < 0 ? end : close + 2;
        } else if (c == QLatin1Char('"') || c == QLatin1Char('\'')) {
            const QChar quote = c;
            ++pos;
            while (pos < end && css.at(pos) != quote) {
                if (css.at(pos) == QLatin1Char('\\')) {
                    ++pos;
                }
                ++pos;
            }
            ++pos;
        } else if (c == QLatin1Char('{')) {
            // The rule prelude is the text after the last statement
            // separator, so that top-level statements such as @import are
            // not included.
            int preludeStart = start;
            const int cut = qMax(css.lastIndexOf(QLatin1Char(';'), pos - 1), css.lastIndexOf(QLatin1Char('}'), pos - 1));
            if (cut >= start) {
                preludeStart = cut + 1;
            }
            const QString prelude = css.mid(preludeStart, pos - preludeStart).trimmed();
            const int close = matchingBrace(css, pos, end);
            if (close < 0) {
                return;
            }
            if (prelude.startsWith(QLatin1Char('@'))) {
                collectRootBlocks(css, pos + 1, close, blocks);
            } else if (prelude.contains(u":root"_s, Qt::CaseInsensitive)) {
                blocks.append(css.mid(preludeStart, close - preludeStart + 1));
            }
            pos = close + 1;
            start = pos;
        } else {
            ++pos;
        }
    }
}

// Extracts all :root declaration blocks from \a css. These define the custom
// properties that var() references are resolved against.
QString extractRootBlocks(const QString &css)
{
    QStringList blocks;
    collectRootBlocks(css, 0, css.size(), blocks);
    return blocks.join(u"\n"_s);
}

// Removes custom property declarations whose value contains a
// linear-gradient(). The CSS parser cannot tokenize those, and var()
// references resolving to a gradient are not supported.
QString stripGradientDeclarations(QString css)
{
    static const QRegularExpression gradientDeclarationRe(
        u"[ \\t]*--[^:;{}]+:[^;{}]*linear-gradient\\([^;{}]*;"_s,
        QRegularExpression::CaseInsensitiveOption);
    return css.remove(gradientDeclarationRe);
}

// Removes @import statements since the import closure is inlined by the caller.
QString stripImportStatements(QString css)
{
    static const QRegularExpression importRe(
        u"^[ \\t]*@import\\s+[^;]*;[ \\t]*\\r?\\n"_s,
        QRegularExpression::MultilineOption);
    return css.remove(importRe);
}

// Returns the id of a url() sentinel that marks a preprocessed linear
// gradient, or -1 if the value is not such a sentinel.
int linearGradientId(const cssparser::Value &value)
{
    if (value.type() != cssparser::Value::Type::Url) {
        return -1;
    }

    const std::string name = fs::path{value.get<std::string>()}.filename().string();
    static constexpr std::string_view prefix = "union-internal-linear-gradient-";
    if (!name.starts_with(prefix)) {
        return -1;
    }

    try {
        return std::stoi(name.substr(prefix.size()));
    } catch (const std::invalid_argument &) {
        return -1;
    }
}

// Fills in the unset (-1) stop positions of a gradient: the first stop is at
// 0 and the last at 1, stops without an explicit position are distributed
// evenly between their neighbors, matching the CSS color-stop rules.
void distributeStopPositions(QVector<qreal> &positions)
{
    const int count = positions.size();
    if (count < 2) {
        return;
    }

    if (positions.first() < 0) {
        positions.first() = 0.0;
    }
    if (positions.last() < 0) {
        positions.last() = 1.0;
    }

    for (int i = 1; i < count - 1; ++i) {
        if (positions[i] >= 0) {
            continue;
        }

        int j = i - 1;
        while (positions[j] < 0) {
            --j;
        }
        int k = i + 1;
        while (positions[k] < 0) {
            ++k;
        }
        positions[i] = positions[j] + (positions[k] - positions[j]) * (i - j) / (k - j);
    }

    for (int i = 1; i < count; ++i) {
        positions[i] = qMax(positions[i], positions[i - 1]);
    }
}

template<typename T>
inline void setImage(T *output, const fs::path &rootPath, const cssparser::Property &property)
{
    PropertyGroupBuilder image(output, &T::image, &T::setImage);

    fs::path path = rootPath / to_path(property.value());
    if (!fs::exists(path)) {
        qCWarning(UNION_CSS) << "Could not load image" << path.string();
        return;
    }

    image->setSource(path);

    if (property.values().size() > 1) {
        auto value = property.value(1);
        if (matches_keyword(value, u"mask"_s)) {
            image->setFlags(ImageFlag::Mask);
        } else if (matches_keyword(value, u"inverted-mask"_s)) {
            image->setFlags(ImageFlag::InvertedMask);
        }
        image->setMaskColor(to_color(property.value(2)));
    }
}

template<typename T>
inline void setAlignment(T *output, const cssparser::Property &property)
{
    PropertyGroupBuilder alignment(output, &T::alignment, &T::setAlignment);

    /* clang-format off */
    switchString(property
        ,Default{[&]{
            if (property.values().size() == 4) {
                alignment->setContainer(toEnumValue<AlignmentContainer>(property.value(0)));
                alignment->setHorizontal(toEnumValue<Alignment>(property.value(1)));
                alignment->setVertical(toEnumValue<Alignment>(property.value(2)));
                alignment->setOrder(property.value<int>(3));
            }
        }}
        ,Case{EndsWith{"container"}, [&](auto &&value) {
            alignment->setContainer(toEnumValue<AlignmentContainer>(value));
        }}
        ,Case{EndsWith{"horizontal"}, [&](auto &&value) {
            alignment->setHorizontal(toEnumValue<Alignment>(value));
        }}
        ,Case{EndsWith{"vertical"}, [&](auto &&value) {
            alignment->setVertical(toEnumValue<Alignment>(value));
        }}
        ,Case{EndsWith{"order"}, [&](CssValue &&value) {
            alignment->setOrder(value.get<int>());
        }}
    );
    /* clang-format on */
}

inline void sizeFromProperty(SizePropertyGroup *output, const cssparser::Property &property)
{
    /* clang-format off */
    switchString(property
        ,Default{[&] {
            if (property.values().size() == 1) {
                auto value = to_px(property.value());
                output->setLeft(value);
                output->setRight(value);
                output->setTop(value);
                output->setBottom(value);
            } else if (property.values().size() == 2) {
                auto horizontal = to_px(property.value(0));
                auto vertical = to_px(property.value(1));
                output->setLeft(horizontal);
                output->setRight(horizontal);
                output->setTop(vertical);
                output->setBottom(vertical);
            } else if (property.values().size() == 3) {
                output->setTop(to_px(property.value(0)));
                output->setRight(to_px(property.value(1)));
                output->setBottom(to_px(property.value(2)));
                output->setLeft(to_px(property.value(1)));
            } else if (property.values().size() == 4) {
                output->setTop(to_px(property.value(0)));
                output->setRight(to_px(property.value(1)));
                output->setBottom(to_px(property.value(2)));
                output->setLeft(to_px(property.value(3)));
            }
        }}
        ,Case{EndsWith{"left"}, [&](auto &&value) {
            output->setLeft(to_px(value));
        }}
        ,Case{EndsWith{"right"}, [&](auto &&value) {
            output->setRight(to_px(value));
        }}
        ,Case{EndsWith{"top"}, [&](auto &&value) {
            output->setTop(to_px(value));
        }}
        ,Case{EndsWith{"bottom"}, [&](auto &&value) {
            output->setBottom(to_px(value));
        }}
    );
    /* clang-format on */
}

template<typename T>
inline void setDirectionValue(T *output, const std::string &baseName, const cssparser::Property &property)
{
    QList<QByteArray> directions;
    QList<QByteArray> properties;
    QList<cssparser::Value> values;

    auto parts = QByteArray(property.name()).split('-');
    if (parts.isEmpty() || parts.first() != QByteArrayView(baseName)) {
        qCDebug(UNION_CSS) << "Ignoring invalid property assignment of" << parts << "expected" << baseName;
        return;
    }

    if (parts.size() == 1) {
        directions = {"left", "right", "top", "bottom"};
        properties = {"width", "style", "color"};

        if (property.values().size() == 1 && property.value().type() == cssparser::Value::Type::String) {
            values = {cssparser::Value{}, property.value(), cssparser::Value{}};
        } else {
            values = {property.value(0), property.value(1), property.value(2)};
        }
    } else if (parts.size() == 2) {
        auto propertyName = parts.last();
        if (propertyName == "width" || propertyName == "style" || propertyName == "color") {
            directions = {"left", "right", "top", "bottom"};
            properties = {propertyName};
            values = {property.value()};
        } else {
            directions = {propertyName};
            properties = {"width", "style", "color"};

            if (property.values().size() == 1 && matches_keyword(property.value(), u"none"_s)) {
                values = {cssparser::Value{}, property.value(), cssparser::Value{}};
            } else {
                values = {property.value(0), property.value(1), property.value(2)};
            }
        }
    } else {
        directions = {parts.at(1)};
        properties = {parts.at(2)};
        values = {property.value()};
    }

    auto setLineValue = [](auto &&line, const QByteArray &property, const cssparser::Value &value) {
        if (property == "width" || property == "size") {
            line->setSize(to_px(value));
        } else if (property == "style") {
            line->setStyle(toEnumValue<Union::Properties::LineStyle>(value.get<std::string>()));
        } else if (property == "color") {
            line->setColor(to_color(value));
        }
    };

    for (const auto &direction : std::as_const(directions)) {
        for (qsizetype i = 0; i < properties.size(); ++i) {
            auto property = properties.at(i);
            auto value = values.at(i);
            if (direction == "left") {
                setLineValue(PropertyGroupBuilder(output, &T::left, &T::setLeft), property, value);
            } else if (direction == "right") {
                setLineValue(PropertyGroupBuilder(output, &T::right, &T::setRight), property, value);
            } else if (direction == "top") {
                setLineValue(PropertyGroupBuilder(output, &T::top, &T::setTop), property, value);
            } else if (direction == "bottom") {
                setLineValue(PropertyGroupBuilder(output, &T::bottom, &T::setBottom), property, value);
            }
        }
    }
}

bool CssLoader::load(Style::Ptr style)
{
    m_stylePath = style->path() / "contents" / "css" / "style.css";

    cssparser::StyleSheet styleSheet(m_stylePath);

    auto defaultsPath =
        fs::path(QStandardPaths::locate(QStandardPaths::GenericDataLocation, u"union/css/defaults/default.css"_s, QStandardPaths::LocateFile).toStdString());
    styleSheet.import(defaultsPath);

    // The CSS parser cannot tokenize linear-gradient() values, so the theme's
    // files are preprocessed to replace them with url() sentinels. When no
    // gradients are present the regular parser path is used untouched.
    m_gradients.clear();
    std::map<int, std::string> arguments;
    QStringList themeFiles;
    std::set<fs::path> seen;
    collectCssImports(m_stylePath, seen, themeFiles);
    QStringList preprocessed;
    for (const auto &file : themeFiles) {
        preprocessed.append(preprocessLinearGradients(readCssFile(fs::path{file.toStdString()}), arguments));
    }

    if (arguments.empty()) {
        styleSheet.parse();

        const auto paths = styleSheet.paths();
        for (const auto &path : paths) {
            style->addCachePath(path);
        }
    } else {
        // Parse the preprocessed theme text, with the imports already inlined
        // and stripped, after the defaults that import() parsed first.
        styleSheet.parseString(stripImportStatements(preprocessed.join(u""_s)).toStdString());

        for (const auto &file : themeFiles) {
            style->addCachePath(fs::path{file.toStdString()});
        }
        // paths() does not report the import() closure when the sheet is
        // parsed from a string, so add the defaults closure as well.
        QStringList defaultFiles;
        std::set<fs::path> defaultSeen;
        collectCssImports(defaultsPath, defaultSeen, defaultFiles);
        for (const auto &file : defaultFiles) {
            style->addCachePath(fs::path{file.toStdString()});
        }

        // The gradient arguments are re-parsed in a separate sheet, so give
        // that sheet the :root blocks defining the custom properties the
        // arguments may reference through var().
        QString rootVariables = extractRootBlocks(preprocessed.join(u""_s));
        for (const auto &file : defaultFiles) {
            rootVariables += u"\n"_s + extractRootBlocks(readCssFile(fs::path{file.toStdString()}));
        }
        rootVariables = stripGradientDeclarations(rootVariables);

        for (const auto &[id, gradientArguments] : arguments) {
            m_gradients[id] = parseLinearGradient(gradientArguments, rootVariables);
        }
    }

    if (styleSheet.errors().size() > 0) {
        style->setHasErrors(true);

        qCWarning(UNION_CSS) << "Errors encountered while parsing CSS:";
        for (const auto &error : styleSheet.errors()) {
            qCWarning(UNION_CSS) << "In file" << error.file << "on line" << error.line << "column" << error.column << error.message.data();
        }
    }

    for (const auto &rule : styleSheet.rules()) {
        if (rule.properties().empty()) {
            continue;
        }

        auto styleRule = StyleRule::create();
        styleRule->setSelectors(createSelectorList(rule.selector()));

        auto properties = std::make_unique<StylePropertyGroup>();
        createProperties(properties.get(), rule.properties());
        styleRule->setProperties(std::move(properties));
        style->insert(styleRule);
    }

    return true;
}

Union::SelectorList CssLoader::createSelectorList(const cssparser::Selector &selector)
{
    Union::SelectorList result;
    std::ranges::transform(selector.parts(), std::back_inserter(result), [this](const auto &part) {
        return createSelector(part);
    });
    return result;
}

Union::Selector CssLoader::createSelector(const cssparser::SelectorPart &part)
{
    switch (part.kind()) {
    case cssparser::SelectorPart::Kind::Unknown:
    case cssparser::SelectorPart::Kind::RelativeParent:
    case cssparser::SelectorPart::Kind::CombinatorStart:
        // Ignore
        break;
    case cssparser::SelectorPart::Kind::AnyElement:
        return Union::Selector::create<Union::SelectorType::AnyElement>();
    case cssparser::SelectorPart::Kind::Type:
        return Union::Selector::create<Union::SelectorType::Type>(Identifier{part.value().get<std::string>()});
    case cssparser::SelectorPart::Kind::Id:
        return Union::Selector::create<Union::SelectorType::Id>(Identifier{part.value().get<std::string>()});
    case cssparser::SelectorPart::Kind::PseudoClass: {
        auto value = toEnumIntValue<Union::Element::States>(part.value().get<std::string>());
        return Union::Selector::create<Union::SelectorType::State>(Union::Element::State{value});
    }
    case cssparser::SelectorPart::Kind::Class:
        return Union::Selector::create<Union::SelectorType::Hint>(Identifier{part.value().get<std::string>()});
    case cssparser::SelectorPart::Kind::Attribute: {
        auto attributeMatch = part.attributeMatch().value();
        auto name = Identifier{attributeMatch.name()};
        switch (attributeMatch.op()) {
        case cssparser::AttributeMatch::Operator::Exists:
            return Union::Selector::create<Union::SelectorType::AttributeExists>(name);
        case cssparser::AttributeMatch::Operator::Equals:
            return Union::Selector::create<Union::SelectorType::AttributeEquals>(std::make_pair(name, to_qvariant(attributeMatch.value())));
        case cssparser::AttributeMatch::Operator::Includes:
        case cssparser::AttributeMatch::Operator::Prefixed:
        case cssparser::AttributeMatch::Operator::Suffixed:
            // TODO The above should technically not be substring matches
        case cssparser::AttributeMatch::Operator::Substring: {
            auto value = QString::fromStdString(attributeMatch.value().get<std::string>());
            return Union::Selector::create<Union::SelectorType::AttributeSubstringMatch>(std::make_pair(name, value));
        }
        case cssparser::AttributeMatch::Operator::DashMatch:
            // TODO
        case cssparser::AttributeMatch::Operator::None:
            break;
        }

        break;
    }
    case cssparser::SelectorPart::Kind::DocumentRoot:
        // TODO
        break;
    case cssparser::SelectorPart::Kind::DescendantCombinator:
        return Union::Selector::create<Union::SelectorType::DescendantCombinator>();
    case cssparser::SelectorPart::Kind::ChildCombinator:
        return Union::Selector::create<Union::SelectorType::ChildCombinator>();
    }

    return Union::Selector::create();
}

void CssLoader::createProperties(StylePropertyGroup *output, std::span<const cssparser::Property> properties)
{
    /* clang-format off */
    for (const auto &property : properties) {
        switchString(property
            ,Case{{"visibility", u"opacity"}, [&]{
                setDisplayProperty(output, property);
            }}
            ,Case{{"width", "height", "spacing"}, [&]{
                setLayoutProperty(output, property);
            }}
            ,Case{StartsWith{"padding"}, [&]{
                setLayoutProperty(output, property);
            }}
            ,Case{StartsWith{"inset"}, [&]{
                setLayoutProperty(output, property);
            }}
            ,Case{StartsWith{"margin"}, [&]{
                setLayoutProperty(output, property);
            }}
            ,Case{StartsWith{"layout"}, [&]{
                setLayoutProperty(output, property);
            }}
            ,Case{StartsWith{"background"}, [&]{
                setBackgroundProperty(output, property);
            }}
            ,Case{StartsWith{"border"}, [&]{
                setBorderProperty(output, property);
            }}
            ,Case{StartsWith{"outline"}, [&]{
                setOutlineProperty(output, property);
            }}
            ,Case{StartsWith{"text"}, [&]{
                setTextProperty(output, property);
            }}
            ,Case{StartsWith{"font"}, [&]{
                setTextProperty(output, property);
            }}
            ,Case{StartsWith{"icon"}, [&]{
                setIconProperty(output, property);
            }}
            ,Case{"color", [&]{
                setTextProperty(output, property);
                setIconProperty(output, property);
            }}
            ,Case{StartsWith{"shadow"}, [&]{
                setShadowProperty(output, property);
            }}
            ,Case{StartsWith{"box-shadow"}, [&]{
                setShadowProperty(output, property);
            }}
        );
    }
    /* clang-format on */
}

void CssLoader::setDisplayProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder display(output, &StylePropertyGroup::display, &StylePropertyGroup::setDisplay);

    /* clang-format off */
    switchString(property
        ,Case{"visibility", [&](auto &&value) {
            switchString(value
                ,Case{"visible", [&]{ display->setVisible(true); }}
                ,Case{"hidden", [&]{ display->setVisible(false); }}
            );
        }}
        ,Case{"opacity", [&](auto &&value) {
            display->setOpacity(to_number(value));
        }}
    );
    /* clang-format on */
}

void CssLoader::setLayoutProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder layout(output, &StylePropertyGroup::layout, &StylePropertyGroup::setLayout);

    /* clang-format off */
    switchString(property
        ,Case{"width", [&](auto &&value) {
            layout->setWidth(to_px(value));
        }}
        ,Case{"height", [&](auto &&value) {
            layout->setHeight(to_px(value));
        }}
        ,Case{"spacing", [&](auto &&value) {
            layout->setSpacing(to_px(value));
        }}
        ,Case{StartsWith{"layout-alignment"}, [&]{
            setAlignment(layout.instance, property);
        }}
        ,Case{StartsWith{"padding"}, [&]{
            PropertyGroupBuilder padding(layout.instance, &LayoutPropertyGroup::padding, &LayoutPropertyGroup::setPadding);
            sizeFromProperty(padding.instance, property);
        }}
        ,Case{StartsWith{"inset"}, [&]{
            PropertyGroupBuilder inset(layout.instance, &LayoutPropertyGroup::inset, &LayoutPropertyGroup::setInset);
            sizeFromProperty(inset.instance, property);
        }}
        ,Case{StartsWith{"margin"}, [&]{
            PropertyGroupBuilder margins(layout.instance, &LayoutPropertyGroup::margins, &LayoutPropertyGroup::setMargins);
            sizeFromProperty(margins.instance, property);
        }}
    );
    /* clang-format on */
}

void CssLoader::setBackgroundProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder background(output, &StylePropertyGroup::background, &StylePropertyGroup::setBackground);

    auto setGradientProperty = [this, &background](const cssparser::Value &value) {
        if (const int id = linearGradientId(value); id >= 0) {
            if (const auto it = m_gradients.find(id); it != m_gradients.end()) {
                background->setGradient(it->second);
            }
            return true;
        }
        return false;
    };

    /* clang-format off */
    switchString(property
        ,Case{"background", [&](auto &&value) {
            if (setGradientProperty(value)) {
                return;
            }
            // The background shorthand resets the background-image slot, which
            // also covers a gradient from an earlier rule.
            background->setGradient(std::nullopt);
            if (matches_keyword(value, u"none"_s)) {
                background->setColor(Union::Color{});
                background->setImage(ImagePropertyGroup::empty());
            } else if (value.type() == cssparser::Value::Type::Color) {
                background->setColor(to_color(value));
            } else if (value.type() == cssparser::Value::Type::Url) {
                setImage(background.instance, m_stylePath, property);
            }
        }}
        ,Case{"background-color", [&](auto &&value) {
            background->setColor(to_color(value));
        }}
        ,Case{"background-image", [&](auto &&value) {
            if (setGradientProperty(value)) {
                return;
            }
            background->setGradient(std::nullopt);
            if (matches_keyword(value, u"none"_s)) {
                background->setImage(ImagePropertyGroup::empty());
            } else {
                setImage(background.instance, m_stylePath, property);
            }
        }}
        ,Case{"background-image-mask-color", [&](auto &&value) {
            PropertyGroupBuilder image(background.instance, &BackgroundPropertyGroup::image, &BackgroundPropertyGroup::setImage);
            image->setMaskColor(to_color(value));
        }}
    );
    /* clang-format on */
}

void CssLoader::setBorderProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder border(output, &StylePropertyGroup::border, &StylePropertyGroup::setBorder);

    if (property.name().ends_with("radius")) {
        PropertyGroupBuilder corners(output, &StylePropertyGroup::corners, &StylePropertyGroup::setCorners);

        auto setCornerRadius = [](auto &&corner, qreal radius) {
            corner->setRadius(radius);
        };

        /* clang-format off */
        switchString(property
            ,Default{[&]{
                if (property.values().size() == 1) {
                    auto radius = to_px(property.value());
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topLeft, &CornersPropertyGroup::setTopLeft), radius);
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topRight, &CornersPropertyGroup::setTopRight), radius);
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomLeft, &CornersPropertyGroup::setBottomLeft), radius);
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomRight, &CornersPropertyGroup::setBottomRight), radius);
                } else if (property.values().size() == 4) {
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topLeft, &CornersPropertyGroup::setTopLeft),
                                    to_px(property.value(0)));
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topRight, &CornersPropertyGroup::setTopRight),
                                    to_px(property.value(1)));
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomRight, &CornersPropertyGroup::setBottomRight),
                                    to_px(property.value(2)));
                    setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomLeft, &CornersPropertyGroup::setBottomLeft),
                                    to_px(property.value(3)));
                }
            }}
            ,Case{"border-top-left-radius", [&](auto &&value) {
                setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topLeft, &CornersPropertyGroup::setTopLeft), to_px(value));
            }}
            ,Case{"border-top-right-radius", [&](auto &&value) {
                setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::topRight, &CornersPropertyGroup::setTopRight), to_px(value));
            }}
            ,Case{"border-bottom-left-radius", [&](auto &&value) {
                setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomLeft, &CornersPropertyGroup::setBottomLeft), to_px(value));
            }}
            ,Case{"border-bottom-right-radius", [&](auto &&value) {
                setCornerRadius(PropertyGroupBuilder(corners.instance, &CornersPropertyGroup::bottomRight, &CornersPropertyGroup::setBottomRight), to_px(value));
            }}
        );
        /* clang-format on */

        return;
    }

    setDirectionValue(border.instance, "border"s, property);
}

void CssLoader::setOutlineProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder outline(output, &StylePropertyGroup::outline, &StylePropertyGroup::setOutline);
    setDirectionValue(outline.instance, "outline"s, property);
}

void CssLoader::setTextProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder text(output, &StylePropertyGroup::text, &StylePropertyGroup::setText);

    /* clang-format off */
    switchString(property
        ,Case{StartsWith{"text-alignment"}, [&] {
            setAlignment(text.instance, property);
        }}
        ,Case{StartsWith{"font"}, [&]{
            setFontProperty(text.instance, property);
        }}
        ,Case{{"text-transform", "text-decoration", "letter-spacing", "word-spacing"}, [&]{
            setFontProperty(text.instance, property);
        }}
        ,Case{{"color", "text-color"}, [&](auto &&value) {
            text->setColor(to_color(value));
        }}
        ,Case{"text-wrap-mode", [&](auto &&value) {
            // Wrap is shorthand for WrapAtWordBoundaryOrAnywhere
            if (matches_keyword(value, u"wrap"_s)) {
                text->setWrapMode(TextWrapMode::WrapAtWordBoundaryOrAnywhere);
            } else {
                text->setWrapMode(toEnumValue<TextWrapMode>(value));
            }
        }}
        ,Case{"text-elide", [&](auto &&value) {
            text->setElide(toEnumValue<TextElide>(value));
        }}
    );
    /* clang-format on */
}
void CssLoader::setFontProperty(TextPropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder font(output, &TextPropertyGroup::font, &TextPropertyGroup::setFont);

    /* clang-format off */
    switchString(property
        ,Case{u"font-family"_s, [&](auto &&value) {
            font->setFamily(to_string(value));
        }}
        ,Case{u"font-size"_s, [&](CssValue &&value) {
            if (value.type() == cssparser::Value::Type::Dimension) {
                auto dimension = value.get<cssparser::Dimension>();
                if (dimension.unit() == cssparser::Dimension::Unit::Percent || dimension.unit() == cssparser::Dimension::Unit::Rem) {
                    // TODO: We should have a Dimension type in core with units so that we can pass these
                    // on to the output and have it resolve the size to a pixel value.
                    auto appFont = QGuiApplication::font();
                    if (appFont.pointSize() > 0) {
                        font->setSize(appFont.pointSizeF() * 1.333 * dimension.value());
                    } else {
                        font->setSize(appFont.pixelSize() * dimension.value());
                    }
                } else {
                    font->setSize(to_px(value));
                }
            }
        }}
        ,Case{u"font-weight"_s, [&](auto &&value) {
            if (value.type() == cssparser::Value::Type::Integer) {
                // Qt uses fixed weight steps, even though the QFont documentation sort of disagrees.
                int clampedWeight = std::clamp(int((value.template get<int>() / 100.0) * 100), 100, 900);
                font->setWeight(static_cast<QFont::Weight>(clampedWeight));
            } else {
                switchString(value
                    ,Case{"normal", [&]{ font->setWeight(QFont::Weight::Normal); }}
                    ,Case{"bold", [&]{ font->setWeight(QFont::Weight::Bold); }}
                    ,Case{"bolder", [&]{
                        auto appFont = QGuiApplication::font();
                        font->setWeight(QFont::Weight(appFont.weight() + 100));
                    }}
                    ,Case{"lighter", [&]{
                        auto appFont = QGuiApplication::font();
                        font->setWeight(QFont::Weight(appFont.weight() - 100));
                    }}
                );
            }
        }}
        ,Case{u"font-style"_s, [&](auto &&value) {
            switchString(value
                ,Case{u"normal"_s, [&]{ font->setStyle(QFont::StyleNormal); }}
                ,Case{u"italic"_s, [&]{ font->setStyle(QFont::StyleItalic); }}
                ,Case{u"oblique"_s, [&]{ font->setStyle(QFont::StyleOblique); }}
            );
        }}
        ,Case{u"font-stretch"_s, [&](CssValue &&value) {
            if (value.type() == cssparser::Value::Type::Dimension) {
                auto dimension = value.get<cssparser::Dimension>();
                font->setStretch(dimension.value());
            } else {
                switchString(value
                    ,Case{u"ultra-condensed"_s, [&]{ font->setStretch(QFont::Stretch::UltraCondensed); }}
                    ,Case{u"extra-condensed"_s, [&]{ font->setStretch(QFont::Stretch::ExtraCondensed); }}
                    ,Case{u"condensed"_s, [&]{ font->setStretch(QFont::Stretch::Condensed); }}
                    ,Case{u"semi-condensed"_s, [&]{ font->setStretch(QFont::Stretch::SemiCondensed); }}
                    ,Case{u"normal"_s, [&]{ font->setStretch(QFont::Stretch::Unstretched); }}
                    ,Case{u"semi-expanded"_s, [&]{ font->setStretch(QFont::Stretch::SemiExpanded); }}
                    ,Case{u"expanded"_s, [&]{ font->setStretch(QFont::Stretch::Expanded); }}
                    ,Case{u"extra-expanded"_s, [&]{ font->setStretch(QFont::Stretch::ExtraExpanded); }}
                    ,Case{u"ultra-expanded"_s, [&]{ font->setStretch(QFont::Stretch::UltraExpanded); }}
                );
            }
        }}
        ,Case{u"text-transform"_s, [&](CssValue &&value) {
            font->setCapitalization(toEnumValue<QFont::Capitalization>(value.get<std::string>()));
        }}
        ,Case{u"text-decoration"_s, [&](auto &&value) {
            if (matches_keyword(value, u"none"_s)) {
                font->setDecorations(Union::Properties::TextDecorations{});
            } else {
                Union::Properties::TextDecorations decorations;
                for (const auto &v : property.values()) {
                    switchString(v
                        ,Case{u"underline"_s, [&]{ decorations.setFlag(Union::Properties::TextDecoration::Underline); }}
                        ,Case{u"overline"_s, [&]{ decorations.setFlag(Union::Properties::TextDecoration::Overline); }}
                        ,Case{u"line-through"_s, [&]{ decorations.setFlag(Union::Properties::TextDecoration::StrikeThrough); }}
                    );
                }
                font->setDecorations(decorations);
            }
        }}
        ,Case{u"letter-spacing"_s, [&](auto &&value) {
            font->setLetterSpacing(to_px(value));
        }}
        ,Case{u"word-spacing"_s, [&](auto &&value) {
            font->setWordSpacing(to_px(value));
        }}
    );
    /* clang-format on */
}

void CssLoader::setIconProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    PropertyGroupBuilder icon(output, &StylePropertyGroup::icon, &StylePropertyGroup::setIcon);

    /* clang-format off */
    switchString(property
        ,Case{StartsWith{"icon-alignment"}, [&]{
            setAlignment(icon.instance, property);
        }}
        ,Case{u"icon-width"_s, [&](auto &&value) {
            icon->setWidth(to_px(value));
        }}
        ,Case{u"icon-height"_s, [&](auto &&value) {
            icon->setHeight(to_px(value));
        }}
        ,Case{u"icon-size"_s, [&](auto &&value) {
            icon->setWidth(to_px(value));
            icon->setHeight(to_px(value));
        }}
        ,Case{u"icon-name"_s, [&](auto &&value) {
            icon->setName(to_string(value));
        }}
        ,Case{u"icon-source"_s, [&](auto &&value) {
            icon->setSource(QUrl{to_string(value)});
        }}
        ,Case{u"color"_s, [&](auto &&value) {
            icon->setColor(to_color(value));
        }}
        ,Case{u"icon-color"_s, [&](auto &&value) {
            icon->setColor(to_color(value));
        }}
    );
    /* clang-format on */
}

void CssLoader::setShadowProperty(StylePropertyGroup *output, const cssparser::Property &property)
{
    if (property.name() == "box-shadow") {
        if (matches_keyword(property.value(), u"none"_s)) {
            output->setShadow(ShadowPropertyGroup::empty());
        } else {
            PropertyGroupBuilder shadow(output, &StylePropertyGroup::shadow, &StylePropertyGroup::setShadow);

            PropertyGroupBuilder offset(shadow.instance, &ShadowPropertyGroup::offset, &ShadowPropertyGroup::setOffset);
            offset->setHorizontal(to_px(property.value(0)));
            offset->setVertical(to_px(property.value(1)));

            shadow->setBlur(to_px(property.value(2)));
            shadow->setSize(to_px(property.value(3)));
            shadow->setColor(to_color(property.value(4)));
        }
    }
}

Union::LinearGradient CssLoader::parseLinearGradient(const std::string &arguments, const QString &rootVariables)
{
    Union::LinearGradient gradient;

    // The arguments are parsed through the CSS parser itself, behind a dummy
    // property with a wildcard syntax, so that colors and dimensions are
    // tokenized the same way as everywhere else in the style. The :root
    // blocks are included so that var() references in the arguments resolve
    // against the theme's custom properties.
    cssparser::StyleSheet styleSheet(std::filesystem::path{"/dev/null"});
    styleSheet.parseString(rootVariables.toStdString()
                           + std::string{"\n@property union-gradient-arguments { syntax: \"*\"; inherits: false; initial-value: none; }\n"
                                         "foo { union-gradient-arguments: "}
                           + arguments + "; }\n");

    std::vector<cssparser::Value> values;
    for (const auto &rule : styleSheet.rules()) {
        for (const auto &property : rule.properties()) {
            values.assign(property.values().begin(), property.values().end());
        }
    }

    std::size_t i = 0;
    if (!values.empty()) {
        const auto &first = values.at(0);
        if (first.type() == cssparser::Value::Type::Dimension) {
            const auto dimension = first.get<cssparser::Dimension>();
            if (dimension.unit() == cssparser::Dimension::Unit::Degrees) {
                gradient.setAngle(dimension.value());
                i = 1;
            } else if (dimension.unit() == cssparser::Dimension::Unit::Radians) {
                gradient.setAngle(qRadiansToDegrees(dimension.value()));
                i = 1;
            }
        } else if (first.type() == cssparser::Value::Type::Integer) {
            // A bare number is not a valid CSS angle, but accept it as degrees
            // for convenience.
            gradient.setAngle(first.get<int>());
            i = 1;
        } else if (matches_keyword(first, u"to"_s)) {
            i = 1;

            // Collect the one or two direction words after "to".
            QString direction;
            QString corner;
            if (i < values.size() && values.at(i).type() == cssparser::Value::Type::String) {
                direction = to_string(values.at(i)).toLower();
                ++i;
                if (i < values.size() && values.at(i).type() == cssparser::Value::Type::String) {
                    corner = to_string(values.at(i)).toLower();
                    ++i;
                }
            }

            if (corner.isEmpty()) {
                if (direction == u"top"_s) {
                    gradient.setAngle(0.0);
                } else if (direction == u"right"_s) {
                    gradient.setAngle(90.0);
                } else if (direction == u"bottom"_s) {
                    gradient.setAngle(180.0);
                } else if (direction == u"left"_s) {
                    gradient.setAngle(270.0);
                } else {
                    qCWarning(UNION_CSS) << "Unknown direction in linear-gradient value:" << QString::fromStdString(arguments);
                }
            } else if ((direction == u"top"_s && corner == u"right"_s) || (direction == u"right"_s && corner == u"top"_s)) {
                gradient.setAngle(45.0);
            } else if ((direction == u"bottom"_s && corner == u"right"_s) || (direction == u"right"_s && corner == u"bottom"_s)) {
                gradient.setAngle(135.0);
            } else if ((direction == u"bottom"_s && corner == u"left"_s) || (direction == u"left"_s && corner == u"bottom"_s)) {
                gradient.setAngle(225.0);
            } else if ((direction == u"top"_s && corner == u"left"_s) || (direction == u"left"_s && corner == u"top"_s)) {
                gradient.setAngle(315.0);
            } else {
                qCWarning(UNION_CSS) << "Unknown direction in linear-gradient value:" << QString::fromStdString(arguments);
            }
        }
    }

    QVector<Union::LinearGradient::Stop> stops;
    QVector<qreal> positions;
    for (; i < values.size(); ++i) {
        const auto &value = values.at(i);
        if (value.type() == cssparser::Value::Type::Color) {
            stops.append(Union::LinearGradient::Stop{to_color(value), 0.0});
            positions.append(-1.0);
        } else if (!stops.isEmpty()) {
            // A position for the previous color stop.
            qreal position = -1.0;
            if (value.type() == cssparser::Value::Type::Dimension) {
                const auto dimension = value.get<cssparser::Dimension>();
                if (dimension.unit() == cssparser::Dimension::Unit::Percent) {
                    // The parser stores percentages as a fraction.
                    position = dimension.value();
                } else if (dimension.unit() == cssparser::Dimension::Unit::Number) {
                    position = dimension.value();
                }
            } else if (value.type() == cssparser::Value::Type::Integer) {
                position = value.get<int>();
            }
            if (position >= 0) {
                positions.last() = qBound(0.0, position, 1.0);
            }
        }
    }

    if (stops.size() < 2) {
        qCWarning(UNION_CSS) << "Ignoring linear-gradient value with" << stops.size() << "color stops:" << QString::fromStdString(arguments);
        return gradient;
    }

    distributeStopPositions(positions);
    for (qsizetype i = 0; i < stops.size(); ++i) {
        stops[i].position = positions[i];
    }
    gradient.setStops(stops);

    return gradient;
}
