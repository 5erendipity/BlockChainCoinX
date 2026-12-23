#ifndef QVALIDATEDTEXTEDIT_H
#define QVALIDATEDTEXTEDIT_H

#include <QPlainTextEdit>

/** Text edit that can be marked as "invalid" to show input validation feedback. */
class QValidatedTextEdit : public QPlainTextEdit
{
    Q_OBJECT
public:
    explicit QValidatedTextEdit(QWidget *parent = 0);
    void clear();
    void setErrorText(const QString &errorText);

protected:
    void focusInEvent(QFocusEvent *evt);

private:
    bool valid;
    QString errorText;

public slots:
    void setValid(bool valid);

private slots:
    void markValid();
};

#endif // QVALIDATEDTEXTEDIT_H
