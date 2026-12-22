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

#pragma once

#include <QLayout>

#include <vector>

/* A row of controls that folds onto further lines when the window is too narrow for it.
 *
 * Its minimum width is that of its widest item rather than of all of them side by side, so
 * a row of buttons and filters no longer decides how narrow the window around it may get —
 * which is what made the Annotation window impossible to fit into a tight workspace: the
 * Inventory tab's top row alone held it at over 800 pixels.
 *
 * A drop-in for the QHBoxLayout rows it replaces. addStretch() pushes what follows it to the
 * right end of its line, as in a box layout. The spare width of a line goes to its first item
 * whose horizontal size policy is Expanding or Ignored, up to that item's maximum, and the
 * rest to the stretch. A QLabel never ends a line while something follows it, so a label
 * stays with the field it names. An item wider than the whole line gets the line, down to its
 * own minimum width. Items are centered on their line, or put at its top if given
 * Qt::AlignTop (QLayout::setAlignment). */
class FlowLayout : public QLayout {
public:
    explicit FlowLayout(QWidget * parent = nullptr);
    ~FlowLayout() override;

    void addItem(QLayoutItem * item) override;
    void addStretch();
    int count() const override;
    QLayoutItem * itemAt(int index) const override;
    QLayoutItem * takeAt(int index) override;

    Qt::Orientations expandingDirections() const override;
    bool hasHeightForWidth() const override;
    int heightForWidth(int width) const override;
    QSize minimumSize() const override;
    QSize sizeHint() const override;
    void setGeometry(const QRect & rect) override;

private:
    int horizontalGap() const;
    int verticalGap() const;
    // lays the items out in `rect`, moving them only when `apply`; returns the height used
    int arrange(const QRect & rect, bool apply) const;

    std::vector<QLayoutItem *> items;
};
