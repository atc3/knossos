#include "network.h"

#include "buildinfo.h"
#include "dataset.h"
#include "stateInfo.h"
#include "viewer.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDebug>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMultiMap>
#include <QEventLoop>
#include <QJsonDocument>
#include <QJsonValue>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QStandardPaths>
#include <QTimeZone>
#include <QUrl>
#include <QVariant>
#include <QtCore/qglobal.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <cstddef>
#include <cstring>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <vector>

std::atomic<qint64> RevalidatingDiskCache::budgetMib{2048};

namespace {
QByteArray cachedHeader(const QNetworkCacheMetaData& metaData, const QByteArray& name) {
    for (const auto& header : metaData.rawHeaders()) {
        if (header.first.compare(name, Qt::CaseInsensitive) == 0) {
            return header.second;
        }
    }
    return {};
}
/* Past its expiry, so Qt asks the server before every use. That also makes it safe to keep a
 * "no-cache" reply, which only forbids using it unasked: GCS sends that for annotations. */
QNetworkCacheMetaData stale(QNetworkCacheMetaData metaData) {
    metaData.setExpirationDate(QDateTime::fromSecsSinceEpoch(0, QTimeZone::utc()));
    metaData.setSaveToDisk(true);
    return metaData;
}
} // namespace

RevalidatingDiskCache::RevalidatingDiskCache(const Use use) : use{use} {
    setCacheDirectory(QStandardPaths::writableLocation(QStandardPaths::CacheLocation) +
                      (use == Use::Blocks ? "/network/loader" : "/network/main"));
}

qint64 RevalidatingDiskCache::shareMib(const Use use) {
    const auto total = budgetMib.load();
    const auto files = std::min<qint64>(total / 4, 512); // a starter annotation is ~15 MB
    return use == Use::Files ? files : total - files;
}

bool RevalidatingDiskCache::keeps(const QUrl& url) {
    const auto host = url.host();
    const bool gcs = host == "storage.googleapis.com" || host.endsWith(".storage.googleapis.com");
    return gcs && url.scheme() == "https" && url.userInfo().isEmpty() && !url.hasQuery();
}

void RevalidatingDiskCache::applyBudget() {
    const auto bytes = shareMib(use) * 1024 * 1024;
    if (maximumCacheSize() != bytes) {
        setMaximumCacheSize(bytes); // smaller: expire() makes room now
    }
}

QNetworkCacheMetaData RevalidatingDiskCache::metaData(const QUrl& url) {
    applyBudget();
    if (!keeps(url) || maximumCacheSize() == 0) {
        return {};
    }
    const auto metaData = QNetworkDiskCache::metaData(url);
    return metaData.isValid() ? stale(metaData) : metaData;
}

/* QNetworkDiskCache keeps the name private, so this repeats it: a SHA-1 of the URL without its
 * password and fragment, its first 8 bytes printed in base 36 and cut to 8 characters, in one of
 * 16 folders picked by the last of them. Only used to stamp a file when it is read; should a Qt
 * version name its files otherwise, nothing is found to stamp and eviction goes by download
 * order instead, which is QNetworkDiskCache's own. */
QString RevalidatingDiskCache::fileFor(const QString& cacheDirectory, const QUrl& url) {
    QUrl clean{url};
    clean.setPassword({});
    clean.setFragment({});
    const auto sha = QCryptographicHash::hash(clean.toEncoded(), QCryptographicHash::Sha1);
    qlonglong first8;// signed, as Qt reads it; Qt 6 writes a negative one with a minus sign, Qt 5 without
    std::memcpy(&first8, sha.constData(), sizeof(first8));
    const auto id = QByteArray::number(first8, 36).left(8);
    const auto folder = static_cast<uint>(id.at(id.size() - 1)) % 16;
    const int version{QT_VERSION_MAJOR >= 6 ? 9 : 8};// QNetworkDiskCache's CACHE_VERSION: its folder is data<version>
    return QDir{cacheDirectory}.filePath(QString{"data%1/%2/%3.d"}.arg(version).arg(folder, 0, 16).arg(QString::fromLatin1(id)));
}

QIODevice* RevalidatingDiskCache::data(const QUrl& url) {
    auto* device = QNetworkDiskCache::data(url);
    if (device != nullptr) { // served after a 304: stamp it read now, for expire()
        QFile file{fileFor(cacheDirectory(), url)};
        // writable, which Windows wants for a time stamp; ExistingOnly, so a name that misses creates nothing
        if (file.open(QIODevice::ReadWrite | QIODevice::ExistingOnly)) {
            file.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileModificationTime);
        }
    }
    return device;
}

QIODevice* RevalidatingDiskCache::prepare(const QNetworkCacheMetaData& metaData) {
    applyBudget();
    const bool validator =
        !cachedHeader(metaData, "etag").isEmpty() || metaData.lastModified().isValid();
    if (!metaData.isValid() || !keeps(metaData.url()) || maximumCacheSize() == 0 || !validator ||
        cachedHeader(metaData, "cache-control").toLower().contains("no-store")) {
        return nullptr; // without an ETag or a date to ask about, every use would download it again
    }
    return QNetworkDiskCache::prepare(stale(metaData));
}

void RevalidatingDiskCache::updateMetaData(const QNetworkCacheMetaData&) {
    // after a 304 the stored copy stands; rewriting it would copy the whole file for a new date
}

void RevalidatingDiskCache::insert(QIODevice* device) {
    // QNetworkDiskCache calls expire() before it writes the file, so expire() counts it from here
    inserting = device != nullptr ? device->size() + 1024 : 0; // 1024 for the header, as Qt estimates it
    if (knownBytes >= 0) {
        knownBytes += inserting;
    }
    QNetworkDiskCache::insert(device);
    inserting = 0;
}

/* Called by QNetworkDiskCache after an insert, when the maximum shrinks, and to measure it once.
 * Its own version drops the files downloaded first, so the blocks of the dataset used every day
 * would go before ones read once a month ago. This drops what has gone unread the longest:
 * data() stamps a file each time it is served, and a new file is stamped when written. Down to
 * 90%, as QNetworkDiskCache does, so that it is not run again for the next file. */
qint64 RevalidatingDiskCache::expire() {
    if (knownBytes >= 0 && knownBytes <= maximumCacheSize()) {
        return knownBytes; // asked after every insert: walking the folder each time would be slow
    }
    QMultiMap<QDateTime, QString> byLastUse;
    qint64 total{0};
    const auto now = QDateTime::currentDateTimeUtc();
    QDirIterator it{cacheDirectory(), QDir::Files, QDirIterator::Subdirectories};
    while (it.hasNext()) {
        const auto path = it.next();
        const auto info = it.fileInfo();
        if (!path.endsWith(".d")) {
            continue;
        }
        if (path.contains("/prepared/")) { // a download being written, or left behind by a crash
            if (info.fileTime(QFileDevice::FileModificationTime).secsTo(now) > 24 * 3600) {
                QFile::remove(path);
            }
            continue;
        }
        byLastUse.insert(info.fileTime(QFileDevice::FileModificationTime), path);
        total += info.size();
    }
    const auto goal = maximumCacheSize() * 9 / 10;
    for (auto entry = byLastUse.cbegin(); entry != byLastUse.cend() && total + inserting > goal; ++entry) {
        const auto size = QFileInfo{entry.value()}.size();
        if (QFile::remove(entry.value())) {
            total -= size;
        }
    }
    knownBytes = total + inserting;
    return knownBytes;
}

Network::Network(const QObject*) {
    manager.setRedirectPolicy(
        QNetworkRequest::NoLessSafeRedirectPolicy); // default is manual redirect
    // dataset files and annotations opened from a URL: a .k.zip can be large, and is often reopened
    manager.setCache(new RevalidatingDiskCache{RevalidatingDiskCache::Use::Files});
}

std::pair<int, int> Network::checkOnlineMags(const QUrl& url) {
    int lowestAvailableMag = NUM_MAG_DATASETS;
    int highestAvailableMag = 0;
    const auto maxMagCount = static_cast<std::size_t>(std::log2(NUM_MAG_DATASETS)) + 1;

    std::vector<qint64> bytesReceivedAll(maxMagCount);
    std::vector<qint64> bytesTotalAll(maxMagCount);
    std::vector<std::unique_ptr<QNetworkReply>> replies(maxMagCount); // cleanup

    QEventLoop pause;
    int downloadCounter{0};
    for (int currMag = 1; currMag <= NUM_MAG_DATASETS; currMag *= 2) {
        QUrl magUrl = url;
        magUrl.setPath(QString("%1/mag%2/knossos.conf").arg(url.path()).arg(currMag));
        auto* replyPtr = manager.get(QNetworkRequest{magUrl});
        replies[static_cast<std::size_t>(std::log2(currMag))] =
            decltype(replies)::value_type{replyPtr};
        ++downloadCounter;
        QObject::connect(replyPtr, &QNetworkReply::finished,
                         [magUrl, &pause, &downloadCounter, currMag, replyPtr, &lowestAvailableMag,
                          &highestAvailableMag]() {
                             auto& reply = *replyPtr;
                             if (reply.error() == QNetworkReply::NoError) {
                                 lowestAvailableMag = std::min(lowestAvailableMag, currMag);
                                 highestAvailableMag = std::max(highestAvailableMag, currMag);
                             }
                             if (--downloadCounter ==
                                 0) { // exit event loop after last download finished
                                 qDebug() << reply.errorString() << reply.readAll();
                                 pause.exit();
                             }
                         });
        auto processProgress = [this, currMag, &bytesReceivedAll,
                                &bytesTotalAll](qint64 bytesReceived, qint64 bytesTotal) {
            bytesReceivedAll[static_cast<std::size_t>(std::log2(currMag))] = bytesReceived;
            bytesTotalAll[static_cast<std::size_t>(std::log2(currMag))] = bytesTotal;
            const auto received = std::accumulate(std::begin(bytesReceivedAll),
                                                  std::end(bytesReceivedAll), qint64{0});
            const auto total =
                std::accumulate(std::begin(bytesTotalAll), std::end(bytesTotalAll), qint64{0});
            emit Network::progressChanged(received, total);
        };
        emit Network::singleton().startedNetworkRequest(*replyPtr); // register abort
        QObject::connect(replyPtr, &QNetworkReply::downloadProgress, processProgress);
        QObject::connect(replyPtr, &QNetworkReply::uploadProgress, processProgress);
    }

    state->viewer->suspend([&pause]() { return pause.exec(); });
    emit Network::singleton().finishedNetworkRequest();

    if (lowestAvailableMag > highestAvailableMag) {
        throw std::runtime_error{"no mags detected"};
    }

    return {lowestAvailableMag, highestAvailableMag};
}

namespace {
// per thread: the loader thread downloads through blockDownloadExtractData() too
thread_local QString lastNetworkError;
} // namespace

QString Network::lastError() {
    return lastNetworkError;
}

/* A failed download used to be reported as only that: "Failed to read config file from …",
 * or a blank info panel in Choose Dataset. Whether the address was wrong, the data was not
 * public, the server was down or the computer was offline could only be read from the
 * terminal, so every one of those looked the same. */
QString describeReplyError(const QNetworkReply& reply) {
    const auto status = reply.attribute(QNetworkRequest::HttpStatusCodeAttribute);
    if (status.isValid() && status.toInt() >= 400) {
        const auto code = status.toInt();
        auto phrase = reply.attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString().trimmed();
        if (phrase.isEmpty()) { // HTTP/2 sends none
            static const std::map<int, const char*> phrases{
                {400, "Bad Request"},     {401, "Unauthorized"},          {403, "Forbidden"},
                {404, "Not Found"},       {408, "Request Timeout"},       {410, "Gone"},
                {429, "Too Many Requests"}, {500, "Internal Server Error"}, {502, "Bad Gateway"},
                {503, "Service Unavailable"}, {504, "Gateway Timeout"}};
            const auto it = phrases.find(code);
            phrase = it != std::end(phrases) ? it->second : "";
        }
        auto text = QObject::tr("The server answered %1 %2.").arg(code).arg(phrase).replace(" .", ".");
        if (code == 401 || code == 403) {
            text += " " + QObject::tr("It needs a login, or the data is not public.");
        } else if (code == 404 || code == 410) {
            text += " " + QObject::tr("There is nothing at that address.");
        } else if (code == 429 || code >= 500) {
            text += " " + QObject::tr("The server is busy or having trouble; try again later.");
        }
        return text;
    }
    if (reply.error() == QNetworkReply::OperationCanceledError) {
        return QObject::tr("The download was cancelled or timed out.");
    }
    auto text = reply.errorString(); // “Host … not found”, “Connection refused”, “Error opening …: No such file or directory”
    if (!text.endsWith('.')) {
        text += '.';
    }
    if (reply.error() == QNetworkReply::HostNotFoundError || reply.error() == QNetworkReply::TemporaryNetworkFailureError
            || reply.error() == QNetworkReply::NetworkSessionFailedError) {
        text += " " + QObject::tr("Check the internet connection.");
    }
    return text;
}

QPair<bool, QByteArray> blockDownloadExtractData(QNetworkReply& reply,
                                                 QNetworkAccessManager* manager) {
    QEventLoop pause;
    auto lastDataReply = &reply;
    if (manager != nullptr && !reply.request().url().path().endsWith("/auth")
            && Dataset::mayUseCdnAuth(reply.request().url())) {
        // if the request failed for an auth/access error, we want to get an auth token for that
        // path then retry
        QObject::connect(
            &reply, &QNetworkReply::finished, &pause, [&lastDataReply, &pause, manager] {
                if (lastDataReply->error() == QNetworkReply::ContentAccessDenied ||
                    lastDataReply->error() == QNetworkReply::AuthenticationRequiredError) {
                    auto authrequest = lastDataReply->request();
                    QUrl authurl = authrequest.url();
                    authurl.setQuery(QString{"path=%1"}.arg(authurl.path()));
                    authurl.setPath("/auth");
                    authrequest.setUrl(authurl);
                    qDebug() << "cdn auth" << authurl << "isValid" << authurl.isValid();
                    auto& tokenReply = *manager->get(authrequest);

                    QObject::connect(
                        &tokenReply, &QNetworkReply::finished, &pause,
                        [&lastDataReply, &tokenReply, &pause, manager] {
                            auto request = lastDataReply->request();
                            if (tokenReply.error() == QNetworkReply::NoError) {
                                QUrl url = request.url();
                                url.setQuery(
                                    QJsonDocument::fromJson(tokenReply.readAll())["token_string"]
                                        .toString());
                                request.setUrl(url);
                                lastDataReply->deleteLater(); // schedule deletion now to point to a
                                                              // new reply
                                lastDataReply = manager->get(request);
                                QObject::connect(lastDataReply, &QNetworkReply::finished, &pause,
                                                 &QEventLoop::quit);
                                QObject::connect(lastDataReply, &QNetworkReply::downloadProgress,
                                                 &Network::singleton(), &Network::progressChanged);
                                QObject::connect(lastDataReply, &QNetworkReply::uploadProgress,
                                                 &Network::singleton(), &Network::progressChanged);
                            } else {
                                qWarning() << "error while fetching tha auth token:"
                                           << tokenReply.errorString();
                                pause.quit();
                            }
                            tokenReply.deleteLater();
                        });
                } else {
                    pause.quit();
                }
            });
    } else {
        QObject::connect(lastDataReply, &QNetworkReply::finished, &pause, &QEventLoop::quit);
        QObject::connect(lastDataReply, &QNetworkReply::downloadProgress, &Network::singleton(),
                         &Network::progressChanged);
        QObject::connect(lastDataReply, &QNetworkReply::uploadProgress, &Network::singleton(),
                         &Network::progressChanged);
    }
    emit Network::singleton().startedNetworkRequest(*lastDataReply);
    if (!lastDataReply->isFinished()) { // workaround for replies that don’t notify their completion
        state->viewer->suspend([&pause]() { return pause.exec(); });
    }
    emit Network::singleton().finishedNetworkRequest();

    lastNetworkError.clear();
    if (lastDataReply->error() != QNetworkReply::NoError) {
        qDebug() << lastDataReply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                 << lastDataReply->error() << lastDataReply->errorString();
        lastNetworkError = describeReplyError(*lastDataReply);
    }
    lastDataReply->deleteLater();
    return {lastDataReply->error() == QNetworkReply::NoError, lastDataReply->readAll()};
}

QPair<bool, QByteArray> Network::refresh(const QUrl& url, const int stallTimeoutMs) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QApplication::applicationName() + "/" + KREVISION);
    if (stallTimeoutMs > 0) {
        request.setTransferTimeout(stallTimeoutMs);
    }
    auto& reply = *manager.get(request);
    return blockDownloadExtractData(reply, &manager);
}

QPair<bool, QByteArray> Network::refreshRange(const QUrl& url, const quint64 begin, const quint64 end) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QApplication::applicationName() + "/" + KREVISION);
    request.setRawHeader("Range", QString("bytes=%1-%2").arg(begin).arg(end).toUtf8());
    auto& reply = *manager.get(request);
    return blockDownloadExtractData(reply, &manager);
}

QPair<bool, QByteArray> Network::login(const QUrl& url, const QString& username,
                                       const QString& password) {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader,
                      QApplication::applicationName() + "/" + KREVISION);
    QString authorizationData = "Basic " + QString{username + ":" + password}.toUtf8().toBase64();
    request.setRawHeader("Authorization", authorizationData.toUtf8());
    auto& reply = *manager.get(request);
    return blockDownloadExtractData(reply);
}

QPair<bool, QByteArray> Network::send(const QUrl& url, const QString& method,
                                      const QString& contentTypeHeader, const QByteArray& data) {
    if (method != "post" && method != "put") {
        return qMakePair(false, QByteArray());
    }

    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::ContentTypeHeader, contentTypeHeader);
    QNetworkReply* reply;
    if (method == "post") {
        reply = manager.post(request, data);
    } else {
        reply = manager.put(request, data);
    }
    return blockDownloadExtractData(*reply);
}
