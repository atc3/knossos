#pragma once

#include "http1accessmanager.h"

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
/* Why a reply failed, as a sentence for a message: the HTTP status the server answered, or
 * what went wrong before it could answer (no such host, connection refused, no such file). */
QString describeReplyError(const QNetworkReply& reply);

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
 * thread, each in its own folder.
 *
 * Both together stay within one budget (budgetMib). When it is full, what has gone unread the
 * longest goes first, not what was downloaded first. */
class RevalidatingDiskCache : public QNetworkDiskCache {
  public:
    // MiB for both caches together, from the dataset dialog; 0 keeps nothing and empties them
    static std::atomic<qint64> budgetMib;
    enum class Use { Blocks, Files }; // the loader's blocks; annotations and dataset files opened from a URL
    explicit RevalidatingDiskCache(Use use);
    static qint64 shareMib(Use use); // of budgetMib
    static bool keeps(const QUrl& url);
    // QNetworkDiskCache's file for url under cacheDirectory, named as Qt names it: data8/ on Qt 5.15, data9/ on Qt 6
    static QString fileFor(const QString& cacheDirectory, const QUrl& url);
    QNetworkCacheMetaData metaData(const QUrl& url) override;
    QIODevice* data(const QUrl& url) override;
    QIODevice* prepare(const QNetworkCacheMetaData& metaData) override;
    void updateMetaData(const QNetworkCacheMetaData& metaData) override;
    void insert(QIODevice* device) override;

  protected:
    qint64 expire() override;

  private:
    Use use;
    qint64 knownBytes{-1}; // what expire() last counted, plus what was inserted since; -1 until counted
    qint64 inserting{0};   // the size of the file insert() is storing, which is not on disk yet
    void applyBudget();
};

class Network : public QObject {
    Q_OBJECT

  public:
    Http1AccessManager manager;

    explicit Network(const QObject* parent = nullptr);
    static Network& singleton() {
        static Network& network = *new Network;
        return network;
    }

    QPair<bool, QByteArray> login(const QUrl& url, const QString& username,
                                  const QString& password);
    // stallTimeoutMs: give up when no data has arrived for that long; 0 waits for good, as before
    QPair<bool, QByteArray> refresh(const QUrl& url, int stallTimeoutMs = 0);
    /* A byte range of one object, for formats that pack many things into one file.
     *
     * A Neuroglancer shard holds its index and its chunks in a single object, so reading
     * one chunk means asking for its bytes rather than the whole thing — a shard runs to
     * hundreds of megabytes. Goes through the same blocking download as refresh(), token
     * retry included. */
    QPair<bool, QByteArray> refreshRange(const QUrl& url, quint64 begin, quint64 end);
    QPair<bool, QByteArray> send(const QUrl& url, const QString& method,
                                 const QString& contentTypeHeader, const QByteArray& data);
    /* Why the last of the calls above on this thread failed (describeReplyError()), or empty
     * if it succeeded. Read it straight after the call: the next one replaces it. */
    static QString lastError();
    std::pair<int, int> checkOnlineMags(const QUrl& url);

  signals:
    void startedNetworkRequest(QNetworkReply& reply);
    void progressChanged(const qint64 value, const qint64 maxValue);
    void finishedNetworkRequest();
};
