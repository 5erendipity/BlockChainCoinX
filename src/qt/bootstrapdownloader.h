#ifndef BOOTSTRAPDOWNLOADER_H
#define BOOTSTRAPDOWNLOADER_H

#include <QAtomicInt>
#include <QString>
#include <QThread>

class QWidget;

class BootstrapWorker : public QThread
{
    Q_OBJECT

public:
    explicit BootstrapWorker(const QString &archiveUrl, const QString &dataDir, QObject *parent = 0);

    bool isCancelled() const;
    bool succeeded() const { return fSuccess; }
    QString errorMessage() const { return strError; }

    void notifyStatus(const QString &text);
    void notifyRange(int minimum, int maximum);
    void notifyValue(int value);

public slots:
    void requestCancel();

signals:
    void statusChanged(const QString &text);
    void rangeChanged(int minimum, int maximum);
    void valueChanged(int value);

protected:
    void run();

private:
    QString strArchiveUrl;
    QString strDataDir;
    mutable QAtomicInt nCancel;
    bool fSuccess;
    QString strError;
};

// Runs automatic first-launch pruned snapshot download if mainnet datadir has no txleveldb yet.
// Safe to call before AppInit2(). Falls back seamlessly to P2P sync on cancel or server failure.
void MaybeRunBootstrap(QWidget *parent = 0);

#endif // BOOTSTRAPDOWNLOADER_H
