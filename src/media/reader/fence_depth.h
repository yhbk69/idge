#pragma once
#include <QFile>
#include <QImage>
#include <QRect>
#include <algorithm>
#include <cmath>
#include <vector>
#include "rknn_api.h"

// One context per decoder. Keep NPU output only for this frame.
class FenceDepth {
public:
    ~FenceDepth() { if (ctx_) rknn_destroy(ctx_); }
    bool infer(const QString &path, const QImage &frame) {
        map_.clear();
        if (path != path_) {
            if (ctx_) rknn_destroy(ctx_);
            ctx_ = 0;
            path_ = path;
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) return false;
            auto bytes = file.readAll();
            if (rknn_init(&ctx_,bytes.data(),bytes.size(),0,nullptr) != 0) { ctx_=0; return false; }
            rknn_tensor_attr a{};
            if (rknn_query(ctx_,RKNN_QUERY_INPUT_ATTR,&a,sizeof(a)) != 0 ||
                a.n_dims != 4 || a.fmt != RKNN_TENSOR_NHWC || a.dims[0]!=1 ||
                a.dims[1]!=320 || a.dims[2]!=320 || a.dims[3]!=3) {
                rknn_destroy(ctx_); ctx_=0; return false;
            }
        }
        if (!ctx_ || frame.isNull()) return false;
        auto rgb=frame.scaled(320,320,Qt::IgnoreAspectRatio,Qt::SmoothTransformation).convertToFormat(QImage::Format_RGB888);
        rknn_input in{};
        in.buf=rgb.bits(); in.size=320*320*3; in.type=RKNN_TENSOR_UINT8; in.fmt=RKNN_TENSOR_NHWC;
        if (rknn_inputs_set(ctx_,1,&in) || rknn_run(ctx_,nullptr)) return false;
        rknn_output out{}; out.want_float=1;
        if (rknn_outputs_get(ctx_,1,&out,nullptr)) return false;
        if (out.buf && out.size==320*320*sizeof(float)) {
            auto data=static_cast<const float*>(out.buf);
            map_.assign(data,data+320*320);
        }
        rknn_outputs_release(ctx_,1,&out);
        return !map_.empty();
    }
    template<class VisibleGround>
    bool separate(const QRect &box, VisibleGround ground) const {
        if (map_.empty() || box.height()<14 || box.width()<6 || box.bottom()>=317) return false;
        std::vector<float> body,left,right;
        int y=box.bottom()-1;
        auto sample=[&](int x,int row,std::vector<float> &v){
            if (x<0 || row<0 || x>=320 || row>=320) return;
            float z=map_[row*320+x];
            if (std::isfinite(z) && z>0.05f && z<150.f) v.push_back(z);
        };
        for(int dy=-2;dy<=2;++dy) for(int dx=-2;dx<=2;++dx)
            sample(box.center().x()+dx,y-box.height()/8+dy,body);
        for(int dx=3;dx<=12;++dx) for(int dy=-1;dy<=1;++dy) {
            int l=box.left()-dx,r=box.right()+dx;
            if (ground(l,y+dy)) sample(l,y+dy,left);
            if (ground(r,y+dy)) sample(r,y+dy,right);
        }
        if (std::min({body.size(),left.size(),right.size()})<12) return false;
        auto median=[](std::vector<float>&v){std::sort(v.begin(),v.end());return v[v.size()/2];};
        float b=median(body),l=median(left),r=median(right);
        for(auto *v:{&body,&left,&right}) if ((*v)[3*v->size()/4] > 1.12f*(*v)[v->size()/4]) return false;
        return std::max(l,r)<1.12f*std::min(l,r) && (b<0.72f*std::min(l,r) || b>1.38f*std::max(l,r));
    }
private:
    QString path_;
    rknn_context ctx_=0;
    std::vector<float> map_;
};
