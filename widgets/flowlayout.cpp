/*
 *  This file is a part of KNOSSOS.
 *
 *  (C) Copyright 2007-2018
 *  Max-Planck-Gesellschaft zur Foerderung der Wissenschaften e.V.
 *
 *  KNOSSOS is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 2 of
 *  the License as published by the Free Software Foundation.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 *
 *  For further information, visit https://knossos.app
 *  or contact knossosteam@gmail.com
 */

#include "flowlayout.h"

#include <QLabel>
#include <QSpacerItem>
#include <QStyle>
#include <QWidget>

#include <algorithm>

namespace {
bool isStretch(QLayoutItem * item) {
    return item->spacerItem() != nullptr;
}
bool isLabel(QLayoutItem * item) {
    return item->widget() != nullptr && qobject_cast<QLabel *>(item->widget()) != nullptr;
}
/* Expanding, or Ignored: Qt reads Ignored as "as much space as possible", but leaves it out
 * of expandingDirections(), where a box layout would still grow it through a stretch factor. */
bool takesSlack(QLayoutItem * item) {
    return item->expandingDirections().testFlag(Qt::Horizontal)
        || (item->widget() != nullptr && item->widget()->sizePolicy().horizontalPolicy() == QSizePolicy::Ignored);
}
}

FlowLayout::FlowLayout(QWidget * parent) : QLayout(parent) {}

FlowLayout::~FlowLayout() {
    while (auto * item = takeAt(0)) {
        delete item;
    }
}

void FlowLayout::addItem(QLayoutItem * item) {
    items.push_back(item);
    invalidate();
}

void FlowLayout::addStretch() {
    addItem(new QSpacerItem(0, 0, QSizePolicy::Expanding, QSizePolicy::Minimum));
}

int FlowLayout::count() const {
    return static_cast<int>(items.size());
}

QLayoutItem * FlowLayout::itemAt(const int index) const {
    return index >= 0 && index < count() ? items[static_cast<std::size_t>(index)] : nullptr;
}

QLayoutItem * FlowLayout::takeAt(const int index) {
    if (index < 0 || index >= count()) {
        return nullptr;
    }
    auto * item = items[static_cast<std::size_t>(index)];
    items.erase(std::begin(items) + index);
    invalidate();
    return item;
}

Qt::Orientations FlowLayout::expandingDirections() const {
    return {};
}

bool FlowLayout::hasHeightForWidth() const {
    return true;
}

int FlowLayout::heightForWidth(const int width) const {
    return arrange(QRect(0, 0, width, 0), false);
}

int FlowLayout::horizontalGap() const {
    if (spacing() >= 0) {
        return spacing();
    }
    const auto * w = parentWidget();
    const auto gap = w != nullptr ? w->style()->pixelMetric(QStyle::PM_LayoutHorizontalSpacing, nullptr, w) : -1;
    return gap >= 0 ? gap : 6;
}

int FlowLayout::verticalGap() const {
    if (spacing() >= 0) {
        return spacing();
    }
    const auto * w = parentWidget();
    const auto gap = w != nullptr ? w->style()->pixelMetric(QStyle::PM_LayoutVerticalSpacing, nullptr, w) : -1;
    return gap >= 0 ? gap : 4;
}

/* The widest thing that cannot be broken: an item, or a label with the item it names. */
QSize FlowLayout::minimumSize() const {
    const auto gap = horizontalGap();
    int width = 0, height = 0, carried = 0;
    for (auto * item : items) {
        if (item->isEmpty() || isStretch(item)) {
            continue;
        }
        const auto min = item->minimumSize();
        const auto w = carried + min.width();
        width = std::max(width, w);
        height = std::max(height, item->sizeHint().height());
        carried = isLabel(item) ? w + gap : 0;
    }
    const auto m = contentsMargins();
    return QSize(width + m.left() + m.right(), height + m.top() + m.bottom());
}

QSize FlowLayout::sizeHint() const {
    const auto gap = horizontalGap();
    int width = 0, height = 0;
    bool first = true;
    for (auto * item : items) {
        if (item->isEmpty() || isStretch(item)) {
            continue;
        }
        width += (first ? 0 : gap) + item->sizeHint().width();
        height = std::max(height, item->sizeHint().height());
        first = false;
    }
    const auto m = contentsMargins();
    return QSize(width + m.left() + m.right(), height + m.top() + m.bottom());
}

void FlowLayout::setGeometry(const QRect & rect) {
    QLayout::setGeometry(rect);
    arrange(rect, true);
}

int FlowLayout::arrange(const QRect & rect, const bool apply) const {
    const auto m = contentsMargins();
    const auto area = rect.adjusted(m.left(), m.top(), -m.right(), -m.bottom());
    const auto available = std::max(1, area.width());
    const auto hgap = horizontalGap();
    const auto vgap = verticalGap();

    struct Placed {
        QLayoutItem * item;
        int width;// 0 for a stretch
    };
    std::vector<Placed> line;
    int y = area.y();
    bool anyLine = false;
    const auto widthOf = [&](const std::vector<Placed> & l){
        int w = 0;
        bool first = true;
        for (const auto & p : l) {
            if (!isStretch(p.item)) {
                w += (first ? 0 : hgap) + p.width;
                first = false;
            }
        }
        return w;
    };
    const auto flush = [&](){
        if (line.empty()) {
            return;
        }
        int height = 0;
        for (const auto & p : line) {
            if (!isStretch(p.item)) {
                height = std::max(height, p.item->sizeHint().height());
            }
        }
        if (anyLine) {
            y += vgap;
        }
        if (apply) {
            /* The slack goes to the first item that expands horizontally, up to its maximum —
             * so a combo box can be narrow in a narrow window and still show its text in a
             * wide one — and what remains to the (first) stretch, as in a box layout. */
            auto slack = std::max(0, available - widthOf(line));
            for (auto & p : line) {
                if (!isStretch(p.item) && takesSlack(p.item)) {
                    const auto grown = std::min(p.item->maximumSize().width(), p.width + slack);
                    slack -= grown - p.width;
                    p.width = grown;
                    break;
                }
            }
            int x = area.x();
            bool first = true, stretched = false;
            for (const auto & p : line) {
                if (isStretch(p.item)) {
                    if (!stretched) {
                        x += slack;
                        stretched = true;
                    }
                    continue;
                }
                if (!first) {
                    x += hgap;
                }
                const auto h = std::min(height, p.item->sizeHint().height());
                const auto top = p.item->alignment().testFlag(Qt::AlignTop) ? y : y + (height - h) / 2;
                p.item->setGeometry(QRect(x, top, p.width, h));
                x += p.width;
                first = false;
            }
        }
        y += height;
        anyLine = true;
        line.clear();
    };

    for (auto * item : items) {
        if (isStretch(item)) {
            line.push_back({item, 0});
            continue;
        }
        if (item->isEmpty()) {
            continue;
        }
        const auto width = std::max(item->minimumSize().width(), std::min(item->sizeHint().width(), available));
        const auto used = widthOf(line);
        const bool hasItems = used > 0;
        if (hasItems && used + hgap + width > available) {
            // a label goes down with the item it names, unless it would leave its line empty
            std::vector<Placed> carry;
            while (!line.empty() && (isStretch(line.back().item) || isLabel(line.back().item))) {
                const bool label = isLabel(line.back().item);
                carry.insert(std::begin(carry), line.back());
                line.pop_back();
                if (label) {
                    break;
                }
            }
            if (widthOf(line) == 0) {
                line.insert(std::end(line), std::begin(carry), std::end(carry));
                carry.clear();
            }
            flush();
            line = std::move(carry);
        }
        line.push_back({item, width});
    }
    flush();
    return y - rect.y() + m.bottom();
}
