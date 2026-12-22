#include "intensitywindowsettings.h"

#include "widgets/GuiConstants.h"

#include <QCryptographicHash>
#include <QSettings>
#include <QVariantList>

namespace intensitywindow {

QString layerKey(const Dataset & layer) {
    return layer.url.toString() + '|' + layer.experimentname + '|' + layer.description;
}

namespace {
// QSettings would read slashes in a URL as subgroups, so the key is a hash; the value carries the readable key along
QString settingsKey(const Dataset & layer) {
    return QString::fromLatin1(QCryptographicHash::hash(layerKey(layer).toUtf8(), QCryptographicHash::Sha1).toHex().left(20));
}
}

std::optional<Window> savedWindow(const Dataset & layer) {
    QSettings settings;
    settings.beginGroup(LAYER_CONTRAST);
    const auto value = settings.value(settingsKey(layer)).toList();
    if (value.size() < 2) {
        return std::nullopt;
    }
    bool blackOk{false}, whiteOk{false};
    const Window window{value[0].toDouble(&blackOk), value[1].toDouble(&whiteOk)};
    if (!blackOk || !whiteOk) {
        return std::nullopt;
    }
    return window;
}

void saveWindow(const Dataset & layer, const Window & window) {
    QSettings settings;
    settings.beginGroup(LAYER_CONTRAST);
    settings.setValue(settingsKey(layer), QVariantList{window.black, window.white, layerKey(layer)});
}

void forgetWindow(const Dataset & layer) {
    QSettings settings;
    settings.beginGroup(LAYER_CONTRAST);
    settings.remove(settingsKey(layer));
}

}// namespace intensitywindow
