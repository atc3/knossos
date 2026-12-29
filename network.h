#pragma once

#include <QApplication>
#include <QByteArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkDiskCache>
#include <QObject>
#include <QPair>
#include <QString>
#include <QWidget>
#include <QtCore/QObject>
#include <QtCore/QtGlobal>
#include <QtGlobal>

#include <atomic>
#include <iterator>
#include <utility>

class QNetworkReply;
class QUrl;

QPair<bool, QByteArray> blockDownloadExtractData(QNetworkReply& reply,
                                                 QNetworkAccessManager* manager = nullptr);

template <typename T> struct WidgetDisabler {
    T& w;
    QWidget* focusWidget;
    bool wasEnabled;
    explicit WidgetDisabler(T& w) :
        w{w},
        wasEnabled{w.isEnabled()} {
        focusWidget = QApplication::focusWidget();
        if (wasEnabled) { // don't explicitely disable a disabled widget
            w.setEnabled(false);
        }
    }
    ~WidgetDisabler() {
        if (wasEnabled) { // don't explicitely disable a disabled widget
            w.setEnabled(true);
        }
        if (focusWidget != nullptr) {
            focusWidget->setFocus();
        }
    }
};

/* Downloads kept on disk between sessions. It never trusts its own copy: every use asks the
 * server whether the file changed (If-None-Match / If-Modified-Since), and only a 304 serves the
 * copy. So a dataset regenerated on the server is never shown stale, and an unchanged one costs a
 * round trip instead of the whole file.
 *
 * Only public Google Cloud Storage objects are kept: no user name or password in the URL, and no
 * query, which is where signed URLs and CDN tokens go. Anything that needs credentials (an
 * Ariadne dataset, say) never reaches the disk. One per QNetworkAccessManager, used on its
 * thread, each in its own folder. */
class RevalidatingDiskCache : public QNetworkDiskCache {
  public:
    // MiB budget for downloaded blocks, from the dataset dialog; 0 keeps nothing and empties the cache
    static std::atomic<qint64> budgetMib;
    // folder name under the cache location; at most capMib of the budget
    RevalidatingDiskCache(const QString& name, qint64 capMib = -1);
    static bool keeps(const QUrl& url);
    QNetworkCacheMetaData metaData(const QUrl& url) override;
    QIODevice* prepare(const QNetworkCacheMetaData& metaData) override;
    void updateMetaData(const QNetworkCacheMetaData& metaData) override;

  private:
    qint64 capMib;
    void applyBudget();
};

class Network : public QObject {
    Q_OBJECT

  public:
    QNetworkAccessManager manager;

    explicit Network(const QObject* parent = nullptr);
    static Network& singleton() {
        static Network& network = *new Network;
        return network;
    }

    QPair<bool, QByteArray> login(const QUrl& url, const QString& username,
                                  const QString& password);
    QPair<bool, QByteArray> refresh(const QUrl& url);
    /* A byte range of one object, for formats that pack many things into one file.
     *
     * A Neuroglancer shard holds its index and its chunks in a single object, so reading
     * one chunk means asking for its bytes rather than the whole thing — a shard runs to
     * hundreds of megabytes. Goes through the same blocking download as refresh(), token
     * retry included. */
    QPair<bool, QByteArray> refreshRange(const QUrl& url, quint64 begin, quint64 end);
    QPair<bool, QByteArray> send(const QUrl& url, const QString& method,
                                 const QString& contentTypeHeader, const QByteArray& data);
    std::pair<int, int> checkOnlineMags(const QUrl& url);

  signals:
    void startedNetworkRequest(QNetworkReply& reply);
    void progressChanged(const qint64 value, const qint64 maxValue);
    void finishedNetworkRequest();
};
