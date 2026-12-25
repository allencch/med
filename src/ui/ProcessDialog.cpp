#include <QVBoxLayout>
#include <QFile>
#include <QKeyEvent>
#include <QLineEdit>
#include <QRegularExpression>
#include <QShowEvent>
#include <QtUiTools/QUiLoader>
#include "ui/ProcessDialog.hpp"

ProcessDialog::ProcessDialog(QWidget* parent) : QDialog(parent) {
    QUiLoader loader;
    QFile file(":/ui/process.ui");
    if (!file.open(QFile::ReadOnly)) {
        // Handle the error, e.g., log it or show a message box
        qWarning() << "Could not open file for reading:" << file.errorString();
        return;
    }
    QWidget* widget = loader.load(&file, this);
    file.close();

    treeWidget_ = widget->findChild<QTreeWidget*>("processTreeWidget");
    if (treeWidget_) {
        connect(treeWidget_, &QTreeWidget::itemDoubleClicked, this, &ProcessDialog::onDoubleClicked);
    }
    filterEdit_ = widget->findChild<QLineEdit*>("filterEdit");
    if (filterEdit_) {
        connect(filterEdit_, &QLineEdit::textChanged, this, &ProcessDialog::applyFilter);
    }

    QVBoxLayout* layout = new QVBoxLayout(this);
    layout->addWidget(widget);
    setLayout(layout);
    setWindowTitle("Select Process");
    resize(400, 500);
}

void ProcessDialog::setProcessList(const std::vector<Process>& processes) {
    if (!treeWidget_) return;
    treeWidget_->clear();
    for (auto it = processes.rbegin(); it != processes.rend(); ++it) {
        const auto& p = *it;
        auto* item = new QTreeWidgetItem(treeWidget_);
        item->setText(0, QString::number(p.getPid()));
        item->setText(1, QString::fromStdString(p.getCmdline()));
    }
    applyFilter();
}

void ProcessDialog::applyFilter() {
    if (!treeWidget_) return;

    QStringList keywords;
    if (filterEdit_) {
        keywords = filterEdit_->text().split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
    }

    for (int i = 0; i < treeWidget_->topLevelItemCount(); ++i) {
        QTreeWidgetItem* item = treeWidget_->topLevelItem(i);
        const QString cmdline = item->text(1);
        bool matches = true;
        for (const QString& keyword : keywords) {
            if (!cmdline.contains(keyword, Qt::CaseInsensitive)) {
                matches = false;
                break;
            }
        }
        item->setHidden(!matches);
    }

    QTreeWidgetItem* current = treeWidget_->currentItem();
    if (current && current->isHidden()) {
        QTreeWidgetItem* firstVisible = nullptr;
        for (int i = 0; i < treeWidget_->topLevelItemCount(); ++i) {
            QTreeWidgetItem* item = treeWidget_->topLevelItem(i);
            if (!item->isHidden()) {
                firstVisible = item;
                break;
            }
        }
        treeWidget_->setCurrentItem(firstVisible);
    }
}

void ProcessDialog::showEvent(QShowEvent* event) {
    if (filterEdit_) {
        filterEdit_->setFocus(Qt::OtherFocusReason);
    }
    applyFilter();
    QDialog::showEvent(event);
}

void ProcessDialog::onDoubleClicked(QTreeWidgetItem* item, int) {
    pid_t pid = item->text(0).toInt();
    QString name = item->text(1);
    emit processSelected(pid, name);
    accept();
}

void ProcessDialog::keyPressEvent(QKeyEvent* event) {
    if ((event->key() == Qt::Key_Enter || event->key() == Qt::Key_Return) && treeWidget_) {
        QTreeWidgetItem* item = treeWidget_->currentItem();
        if (item && !item->isHidden()) {
            onDoubleClicked(item, 0);
            return;
        }
    }
    QDialog::keyPressEvent(event);
}
