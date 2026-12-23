#include "qvalidatedtextedit.h"
#include "guiconstants.h"

QValidatedTextEdit::QValidatedTextEdit(QWidget *parent) :
    QPlainTextEdit(parent),
    valid(true)
{
    connect(this, SIGNAL(textChanged()), this, SLOT(markValid()));
}

void QValidatedTextEdit::setValid(bool valid)
{
    if(valid == this->valid)
    {
        return;
    }

    if(valid)
    {
        setStyleSheet("");
    }
    else
    {
        setStyleSheet(STYLE_INVALID);
        if(!errorText.isEmpty() && toPlainText().isEmpty())
            setPlaceholderText(errorText);
    }

    this->valid = valid;
}

void QValidatedTextEdit::setErrorText(const QString &errorText)
{
    this->errorText = errorText;
}

void QValidatedTextEdit::focusInEvent(QFocusEvent *evt)
{
    setValid(true);
    QPlainTextEdit::focusInEvent(evt);
}

void QValidatedTextEdit::markValid()
{
    setValid(true);
}

void QValidatedTextEdit::clear()
{
    setValid(true);
    QPlainTextEdit::clear();
}
