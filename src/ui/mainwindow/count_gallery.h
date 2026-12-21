#pragma once
#include "theme.h"
#include "qt_image_utils.h"
#include <QAbstractButton>
#include <QApplication>
#include <QDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

// Keep decoded images at preview resolution. Only open the original on demand.
class CountPicture final : public QAbstractButton {
    QPixmap image_;
    QString path_;
public:
    CountPicture() {
        setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Ignored);
        setCursor(Qt::PointingHandCursor);
    }
    void setPhoto(const QString &path,bool face=false) {
        if (path_==path) return;
        path_=path;
        image_=path.isEmpty()?QPixmap():loadThumbnailScaled(path,face?160:1024,face?160:640);
        setEnabled(!path.isEmpty());
        update();
    }
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(theme::color(theme::FIELD)));
        p.drawRoundedRect(rect(),10,10);
        if (image_.isNull()) {
            p.setPen(QColor(theme::color(theme::TEXT_MUTED)));
            p.drawText(rect(),Qt::AlignCenter,path_.isEmpty()?tr("暂无照片"):tr("无图"));
            return;
        }
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        QRect target(QPoint(),image_.size().scaled(size(),Qt::KeepAspectRatio));
        target.moveCenter(rect().center());
        p.drawPixmap(target,image_);
    }
};

class CountGallery final : public QWidget {
    QStringList photos_,faces_;
    CountPicture *scene_=new CountPicture;
    QLabel *caption_=new QLabel;
    QPushButton *prev_=new QPushButton("‹"), *next_=new QPushButton("›");
    QWidget *faceRow_=new QWidget;
    QList<CountPicture *> tiles_;
    QPushButton *more_=new QPushButton;
    int index_=0;
    void display() {
        scene_->setPhoto(photos_.value(index_));
        caption_->setText(photos_.isEmpty()?QString():tr("现场照片   %1 / %2").arg(index_+1).arg(photos_.size()));
        prev_->setVisible(photos_.size()>1);
        next_->setVisible(photos_.size()>1);
        prev_->setEnabled(index_>0);
        next_->setEnabled(index_+1<photos_.size());
    }
    void inspect(QStringList paths,int pos) {
        if (pos<0 || pos>=paths.size()) return;
        QDialog dlg(this);
        dlg.setObjectName("countViewer");
        dlg.setProperty("countScreen",true);
        auto *root=new QVBoxLayout(&dlg);
        auto *bar=new QHBoxLayout;
        root->addLayout(bar);
        auto *back=new QPushButton(tr("‹  返回"));
        auto *left=new QPushButton(tr("上一张"));
        auto *right=new QPushButton(tr("下一张"));
        auto *zoom=new QPushButton(tr("放大"));
        auto *title=new QLabel;
        for (auto *b : {back,left,right,zoom}) b->setStyleSheet(theme::miniButton(theme::FIELD));
        bar->addWidget(back);
        bar->addStretch();
        bar->addWidget(left);
        bar->addWidget(title);
        bar->addWidget(right);
        bar->addStretch();
        bar->addWidget(zoom);
        auto *view=new QScrollArea;
        auto *image=new QLabel;
        image->setAlignment(Qt::AlignCenter);
        view->setWidget(image);
        view->setAlignment(Qt::AlignCenter);
        root->addWidget(view,1);
        bool large=false;
        QPixmap pix;
        auto draw=[&] {
            title->setText(QString("  %1 / %2  ").arg(pos+1).arg(paths.size()));
            left->setEnabled(pos>0);
            right->setEnabled(pos+1<paths.size());
            zoom->setText(large?tr("适应屏幕"):tr("放大"));
            zoom->setEnabled(!pix.isNull());
            const QSize area=view->viewport()->size();
            if (pix.isNull()) {
                image->resize(area);
                image->setText(tr("照片不可用"));
                return;
            }
            const auto scaled=pix.scaled(area*(large?2:1),Qt::KeepAspectRatio,Qt::SmoothTransformation);
            image->resize(scaled.size());
            image->setPixmap(scaled);
            view->ensureVisible(image->width()/2,image->height()/2,area.width()/2,area.height()/2);
        };
        auto load=[&] {
            const QString path=paths.at(pos);
            pix=QPixmap::fromImage(loadImageSafe(path));
            large=false;
            draw();
        };
        connect(back,&QPushButton::clicked,&dlg,&QDialog::reject);
        connect(left,&QPushButton::clicked,&dlg,[&]{--pos;load();});
        connect(right,&QPushButton::clicked,&dlg,[&]{++pos;load();});
        connect(zoom,&QPushButton::clicked,&dlg,[&]{large=!large;draw();});
        connect(qApp,&QApplication::aboutToQuit,&dlg,&QDialog::reject);
        QTimer::singleShot(0,&dlg,load);
        dlg.exec();
    }
public:
    CountGallery() {
        auto *root=new QVBoxLayout(this);
        root->setContentsMargins(0,0,0,0);
        root->setSpacing(8);
        auto *row=new QHBoxLayout;
        for (auto *b : {prev_,next_}) {
            b->setStyleSheet(theme::miniButton(theme::FIELD));
            b->setFixedWidth(54);
        }
        row->addWidget(prev_);
        scene_->setMinimumHeight(182);
        scene_->setEnabled(false);
        scene_->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Expanding);
        row->addWidget(scene_,1);
        row->addWidget(next_);
        root->addLayout(row,1);
        caption_->setSizePolicy(QSizePolicy::Preferred,QSizePolicy::Fixed);
        caption_->setAlignment(Qt::AlignCenter);
        caption_->setStyleSheet(theme::text(theme::TEXT_MUTED,18));
        root->addWidget(caption_);
        auto *strip=new QHBoxLayout(faceRow_);
        strip->setContentsMargins(0,0,0,0);
        strip->setSpacing(6);
        auto *label=new QLabel(tr("人脸"));
        label->setStyleSheet(theme::text(theme::TEXT_MUTED,18));
        label->setSizePolicy(QSizePolicy::Fixed,QSizePolicy::Preferred);
        strip->addWidget(label);
        faceRow_->setFixedHeight(72);
        for(int i=0;i<5;++i) {
            auto *tile=new CountPicture;
            tiles_<<tile;
            tile->setMaximumWidth(96);
            strip->addWidget(tile,1);
            connect(tile,&QAbstractButton::clicked,this,[this,i]{inspect(faces_,i);});
        }
        more_->setStyleSheet(theme::miniButton(theme::FIELD));
        strip->addWidget(more_);

        root->addWidget(faceRow_);
        connect(more_,&QPushButton::clicked,this,[this]{inspect(faces_,5);});
        connect(prev_,&QPushButton::clicked,this,[this]{--index_;display();});
        connect(next_,&QPushButton::clicked,this,[this]{++index_;display();});
        connect(scene_,&QAbstractButton::clicked,this,[this]{inspect(photos_,index_);});
        faceRow_->hide();
        display();
    }
    void setImages(const QStringList &photos,const QStringList &faces) {
        if (photos_!=photos) {
            photos_=photos;
            index_=0;
            display();
        }
        caption_->setVisible(photos.size()>1);
        if (faces_==faces) return;
        faces_=faces;
        faceRow_->setVisible(!faces.isEmpty());
        for(int i=0;i<tiles_.size();++i) {
            tiles_[i]->setPhoto(faces.value(i),true);
            tiles_[i]->setVisible(i<faces.size());
        }
        more_->setVisible(faces.size()>5);
        more_->setText(QString("+%1").arg(faces.size()-5));
    }
};
