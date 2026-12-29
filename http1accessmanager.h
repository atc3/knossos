#pragma once

#include <QNetworkAccessManager>
#include <QNetworkRequest>

/* Qt 6 asks for HTTP/2 by default; KNOSSOS stays on HTTP/1.1, as it was on Qt 5. Qt 6.12 ends the
 * whole HTTP/2 connection with "DATA on invalid stream" when the server is still sending data for
 * a request KNOSSOS has aborted, and every other download on that connection fails with it. The
 * loader aborts requests for cubes that left the view all the time. */
class Http1AccessManager : public QNetworkAccessManager {
protected:
    QNetworkReply * createRequest(Operation op, const QNetworkRequest & request, QIODevice * outgoingData = nullptr) override {
        QNetworkRequest http1{request};
        http1.setAttribute(QNetworkRequest::Http2AllowedAttribute, false);
        return QNetworkAccessManager::createRequest(op, http1, outgoingData);
    }
};
