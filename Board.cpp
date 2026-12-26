// Board.cpp : 笔迹渲染（Direct2D）、橡皮切割、撤销等核心算法（移植自原 JS 版）
#include "Board.h"
#include <algorithm>
#include <cmath>
#include <set>

static constexpr float kPi = 3.14159265358979323846f;

const std::vector<ColorDef> kColors = {
    { L"白色",   ParseHex(L"#ffffff") },
    { L"红色",   ParseHex(L"#ff1000") },
    { L"橙色",   ParseHex(L"#ff8b00") },
    { L"黄色",   ParseHex(L"#ffc510") },
    { L"浅绿",   ParseHex(L"#66d552") },
    { L"深绿",   ParseHex(L"#306c00") },
    { L"蓝色",   ParseHex(L"#326ed9") },
    { L"紫色",   ParseHex(L"#7e57c2") },
    { L"粉色",   ParseHex(L"#ff1ecf") },
    { L"浅粉",   ParseHex(L"#ffc0cb") },
    { L"青色",   ParseHex(L"#4ea1b7") },
    { L"黑色",   ParseHex(L"#000000") },
};

const std::vector<float> kSizes = { 1.f, 2.5f, 5.f, 10.f };
const std::vector<float> kSizeDots = { 4.f, 8.f, 12.f, 16.f };

ColorU ParseHex(const std::wstring& hex)
{
    int r = 255, g = 255, b = 255;
    std::wstring h = hex;
    if (!h.empty() && h[0] == L'#') h.erase(0, 1);
    auto val = [&](int i) {
        wchar_t c = h[i];
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return 0;
    };
    if (h.size() >= 6) {
        r = val(0) * 16 + val(1);
        g = val(2) * 16 + val(3);
        b = val(4) * 16 + val(5);
    }
    return ColorU(255, (unsigned char)r, (unsigned char)g, (unsigned char)b);
}

float DistPt(Pt a, Pt b)
{
    float dx = a.x - b.x, dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

float DistPointToSegment(Pt q, Pt A, Pt B)
{
    float dx = B.x - A.x, dy = B.y - A.y;
    float L2 = dx * dx + dy * dy;
    if (L2 == 0) return DistPt(q, A);
    float t = ((q.x - A.x) * dx + (q.y - A.y) * dy) / L2;
    t = std::max(0.f, std::min(1.f, t));
    float cx = A.x + dx * t, cy = A.y + dy * t;
    float ex = q.x - cx, ey = q.y - cy;
    return std::sqrt(ex * ex + ey * ey);
}

// 二次贝塞尔 -> 三次贝塞尔控制点换算（D2D 几何仅提供三次贝塞尔）
static void AddQuad(ID2D1GeometrySink* sink, Pt A, Pt cp, Pt B)
{
    float c1x = A.x + 2.f / 3.f * (cp.x - A.x);
    float c1y = A.y + 2.f / 3.f * (cp.y - A.y);
    float c2x = B.x + 2.f / 3.f * (cp.x - B.x);
    float c2y = B.y + 2.f / 3.f * (cp.y - B.y);
    sink->AddBezier(D2D1::BezierSegment(D2D1::Point2F(c1x, c1y),
                                        D2D1::Point2F(c2x, c2y),
                                        D2D1::Point2F(B.x, B.y)));
}

static void DrawArrow(ID2D1DeviceContext* ctx, ID2D1Brush* brush, ID2D1StrokeStyle* style,
                      float x1, float y1, float x2, float y2)
{
    float a = std::atan2(y2 - y1, x2 - x1);
    float n = (std::max)(8.f, 10.f);
    ctx->DrawLine(D2D1::Point2F(x2, y2),
                  D2D1::Point2F(x2 - n * std::cos(a - kPi / 6), y2 - n * std::sin(a - kPi / 6)),
                  brush, 1.f, style);
    ctx->DrawLine(D2D1::Point2F(x2, y2),
                  D2D1::Point2F(x2 - n * std::cos(a + kPi / 6), y2 - n * std::sin(a + kPi / 6)),
                  brush, 1.f, style);
}

// 显示前合并亚像素重复点：慢写/高频采样时，大量 0.1~0.3px 的相邻点会产生细碎贝塞尔
// 控制点，叠加抗锯齿后尾部和边缘容易发虚。模型点不删，只精简显示几何；首末点始终保留。
static std::vector<Pt> SimplifyPathForDisplay(const std::vector<Pt>& pts, float width)
{
    std::vector<Pt> out;
    float eps = std::max(0.35f, width * 0.08f);
    for (const Pt& p : pts) {
        if (out.empty() || DistPt(out.back(), p) > eps)
            out.push_back(p);
        else
            out.back() = p; // 用最新点替换近距离旧点，保证末端位置不后退
    }
    if (!pts.empty()) out.back() = pts.back();
    return out;
}

void DrawSmoothPath(ID2D1DeviceContext* ctx, GraphicsResources* res, const std::vector<Pt>& pts,
                    const ColorU& color, float width, float alphaMul, bool fillEndCap)
{
    if (pts.empty() || !ctx || !res) return;
    std::vector<Pt> path = SimplifyPathForDisplay(pts, width);
    ID2D1Brush* brush = res->SolidBrush(MulAlphaU(color, alphaMul));
    if (!brush) return;
    float w = (std::max)(0.5f, width);

    // 仅一个采样点（单击未落笔移动）：用零长度线段 + 圆头线帽画出圆点。
    // 不能用 FillEllipse：D2D 填充几何半径会随视图缩放被放大，而描边线宽走补偿路径，
    // 两者不一致会导致视频放大后圆点按比例变粗、线条粗细正常。
    if (path.size() == 1) {
        ID2D1StrokeStyle* style = res->StrokeStyle(false);
        D2D1_POINT_2F p{ path[0].x, path[0].y };
        D2D1_POINT_2F q{ path[0].x + 0.01f, path[0].y };
        ctx->DrawLine(p, q, brush, w, style);
        return;
    }

    ID2D1StrokeStyle* style = res->StrokeStyle(false);
    if (path.size() < 3) {
        ctx->DrawLine(D2D1::Point2F(path[0].x, path[0].y),
                      D2D1::Point2F(path[1].x, path[1].y), brush, w, style);
        return;
    }

    // 中点二次贝塞尔平滑曲线：路径三角化/抗锯齿栅格化交由 Direct2D/GPU
    ID2D1Factory1* factory = res->D2DFactory();
    if (!factory) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    Pt prev = path[0];
    sink->BeginFigure(D2D1::Point2F(prev.x, prev.y), D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t i = 1; i + 2 < path.size(); ++i) {
        Pt mid{ (path[i].x + path[i + 1].x) / 2.f, (path[i].y + path[i + 1].y) / 2.f };
        AddQuad(sink.Get(), prev, path[i], mid);
        prev = mid;
    }
    AddQuad(sink.Get(), prev, path[path.size() - 2], path.back());
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    ctx->DrawGeometry(geo.Get(), brush, w, style);
    // 视频模式不额外覆盖实心圆点；曲线路径自身的圆头线帽已完成末端描边。
    if (fillEndCap) {
        float r = std::max(0.5f, width / 2.f);
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(path.back().x, path.back().y), r, r), brush);
    }
}

void DrawStroke(ID2D1DeviceContext* ctx, GraphicsResources* res, const Stroke& s,
                float alphaMul, float widthScale, bool fillEndCap)
{
    if (!ctx || !res) return;
    ColorU col = MulAlphaU(s.color, alphaMul);
    ID2D1Brush* brush = res->SolidBrush(col);
    if (!brush) return;
    float ws = std::max(0.2f, widthScale);
    float w = (std::max)(0.5f, s.width * ws);
    ID2D1StrokeStyle* solid = res->StrokeStyle(false);

    switch (s.kind) {
    case StrokeKind::Pen:
        DrawSmoothPath(ctx, res, s.pts, col, s.width * ws, alphaMul, fillEndCap);
        break;

    case StrokeKind::Circle: {
        ctx->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(s.cx, s.cy), s.r, s.r), brush, w, solid);
        float cw = (std::max)(1.5f, s.width * 0.5f * ws);
        float mark = std::max(8.f, s.width * 3);
        ctx->DrawLine(D2D1::Point2F(s.cx - mark, s.cy), D2D1::Point2F(s.cx + mark, s.cy),
                      brush, cw, solid);
        ctx->DrawLine(D2D1::Point2F(s.cx, s.cy - mark), D2D1::Point2F(s.cx, s.cy + mark),
                      brush, cw, solid);
        break;
    }

    case StrokeKind::Line:
        ctx->DrawLine(D2D1::Point2F(s.x1, s.y1), D2D1::Point2F(s.x2, s.y2), brush, w, solid);
        break;

    case StrokeKind::Dashed:
        ctx->DrawLine(D2D1::Point2F(s.x1, s.y1), D2D1::Point2F(s.x2, s.y2),
                      brush, w, res->StrokeStyle(true));
        break;

    case StrokeKind::CoordSys: {
        float cx = s.sx + s.ssize / 2, cy = s.sy + s.ssize / 2;
        ctx->DrawLine(D2D1::Point2F(s.sx, cy), D2D1::Point2F(s.sx + s.ssize, cy), brush, w, solid);
        ctx->DrawLine(D2D1::Point2F(cx, s.sy + s.ssize), D2D1::Point2F(cx, s.sy), brush, w, solid);
        DrawArrow(ctx, brush, solid, s.sx, cy, s.sx + s.ssize, cy);
        DrawArrow(ctx, brush, solid, cx, s.sy + s.ssize, cx, s.sy);
        break;
    }

    case StrokeKind::Quadrant: {
        ctx->DrawLine(D2D1::Point2F(s.sx, s.sy), D2D1::Point2F(s.sx + s.qw, s.sy), brush, w, solid);
        ctx->DrawLine(D2D1::Point2F(s.sx, s.sy), D2D1::Point2F(s.sx, s.sy - s.qh), brush, w, solid);
        DrawArrow(ctx, brush, solid, s.sx, s.sy, s.sx + s.qw, s.sy);
        DrawArrow(ctx, brush, solid, s.sx, s.sy, s.sx, s.sy - s.qh);
        break;
    }
    }
}

void DrawPenIncrement(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const Stroke& s, Pt from, const std::vector<Pt>& pts)
{
    if (pts.empty() || !ctx || !res) return;
    ID2D1Brush* brush = res->SolidBrush(s.color);
    if (!brush) return;
    float w = (std::max)(0.5f, s.width);
    const auto& p = s.pts;

    // 点数足够时按二次贝塞尔中点曲线平滑增量段（与 DrawSmoothPath 同一几何）
    if (p.size() >= 3) {
        Pt p0 = p[p.size() - 3];
        Pt p1 = p[p.size() - 2];
        Pt p2 = p.back();
        Pt m1{ (p0.x + p1.x) / 2.f, (p0.y + p1.y) / 2.f };
        Pt m2{ (p1.x + p2.x) / 2.f, (p1.y + p2.y) / 2.f };
        ID2D1Factory1* factory = res->D2DFactory();
        if (!factory) return;
        ComPtr<ID2D1PathGeometry> geo;
        if (FAILED(factory->CreatePathGeometry(&geo))) return;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(geo->Open(&sink))) return;
        sink->BeginFigure(D2D1::Point2F(m1.x, m1.y), D2D1_FIGURE_BEGIN_HOLLOW);
        AddQuad(sink.Get(), m1, p1, m2);
        sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        ctx->DrawGeometry(geo.Get(), brush, w, res->StrokeStyle(false));
        return;
    }

    ID2D1StrokeStyle* style = res->StrokeStyle(false);
    Pt prev = from;
    for (const auto& cur : pts) {
        ctx->DrawLine(D2D1::Point2F(prev.x, prev.y), D2D1::Point2F(cur.x, cur.y), brush, w, style);
        prev = cur;
    }
}

// 增量追加：画到第 k 个点（0 起）对应的那一段。几何与 DrawSmoothPath 完全一致：
// k=1 为首段两点直线；k>=2 为中点二次贝塞尔段。逐段调用即可拼出整支平滑曲线，
// 不依赖"最后三点"，一帧内合并多个新点时中间段也不会被跳过。
void DrawPenSegmentAt(ID2D1DeviceContext* ctx, GraphicsResources* res,
                      const Stroke& s, size_t k, float widthScale)
{
    if (!ctx || !res || k == 0 || k >= s.pts.size()) return;
    ID2D1Brush* brush = res->SolidBrush(s.color);
    if (!brush) return;
    float w = (std::max)(0.5f, s.width * (std::max)(0.2f, widthScale));
    const auto& p = s.pts;

    if (k == 1) {
        // 首段：两点直线（与全量路径 size<3 分支一致）
        ctx->DrawLine(D2D1::Point2F(p[0].x, p[0].y),
                      D2D1::Point2F(p[1].x, p[1].y), brush, w, res->StrokeStyle(false));
        return;
    }

    Pt a = p[k - 2], b = p[k - 1], c = p[k];
    Pt m1{ (a.x + b.x) / 2.f, (a.y + b.y) / 2.f };
    Pt m2{ (b.x + c.x) / 2.f, (b.y + c.y) / 2.f };
    ID2D1Factory1* factory = res->D2DFactory();
    if (!factory) return;
    ComPtr<ID2D1PathGeometry> geo;
    if (FAILED(factory->CreatePathGeometry(&geo))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geo->Open(&sink))) return;
    sink->BeginFigure(D2D1::Point2F(m1.x, m1.y), D2D1_FIGURE_BEGIN_HOLLOW);
    AddQuad(sink.Get(), m1, b, m2);
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    ctx->DrawGeometry(geo.Get(), brush, w, res->StrokeStyle(false));
}

void ErasePoints(ID2D1DeviceContext* ctx, GraphicsResources* res,
                 const std::vector<Pt>& points, float radius)
{
    if (points.empty() || !ctx || !res) return;
    // destination-out 等效：以透明源做 COPY 混合，把覆盖区域像素替换为全透明
    ID2D1Brush* transparent = res->SolidBrush(ColorU(0, 0, 0, 0));
    if (!transparent) return;
    ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);

    ID2D1StrokeStyle* style = res->StrokeStyle(false);
    if (points.size() == 1) {
        ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(points[0].x, points[0].y), radius, radius),
                         transparent);
    } else {
        for (size_t i = 1; i < points.size(); ++i)
            ctx->DrawLine(D2D1::Point2F(points[i - 1].x, points[i - 1].y),
                          D2D1::Point2F(points[i].x, points[i].y), transparent, radius * 2, style);
        for (size_t i = 0; i < points.size(); ++i)
            ctx->FillEllipse(D2D1::Ellipse(D2D1::Point2F(points[i].x, points[i].y), radius, radius),
                             transparent);
    }
    ctx->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
}

// ---------------- 橡皮命中 ----------------

bool StrokeIntersectsPath(const Stroke& s, const std::vector<Pt>& path, float radius)
{
    if (path.empty()) return false;
    float reach = radius + s.width / 2.f;

    if (s.kind == StrokeKind::Circle) {
        const int steps = 28;
        for (int i = 0; i < steps; ++i) {
            float a = (i / (float)steps) * 2.f * kPi;
            Pt p{ s.cx + std::cos(a) * s.r, s.cy + std::sin(a) * s.r };
            for (const auto& q : path) {
                float dx = p.x - q.x, dy = p.y - q.y;
                if (dx * dx + dy * dy <= reach * reach) return true;
            }
        }
        return false;
    }

    if (s.kind == StrokeKind::Line || s.kind == StrokeKind::Dashed) {
        Pt A{ s.x1, s.y1 }, B{ s.x2, s.y2 };
        for (const auto& q : path)
            if (DistPointToSegment(q, A, B) <= reach) return true;
        return false;
    }

    const auto& pts = s.pts;
    for (size_t i = 0; i + 1 < pts.size(); ++i)
        for (const auto& q : path)
            if (DistPointToSegment(q, pts[i], pts[i + 1]) <= reach) return true;
    for (const auto& p : pts)
        for (const auto& q : path) {
            float dx = p.x - q.x, dy = p.y - q.y;
            if (dx * dx + dy * dy <= reach * reach) return true;
        }
    return false;
}

// ---------------- 笔画切割 ----------------

static std::vector<std::vector<Pt>> SplitPolylineByEraser(
    const std::vector<Pt>& pts, const std::vector<Pt>& erasePath, float reach)
{
    float reach2 = reach * reach;
    struct Edge { Pt a, b; };
    std::vector<Edge> aliveEdges;

    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        Pt A = pts[i], B = pts[i + 1];
        float dx = B.x - A.x, dy = B.y - A.y;
        float L2 = dx * dx + dy * dy;
        if (L2 == 0) continue;
        float L = std::sqrt(L2);

        std::vector<std::pair<float, float>> intervals;
        for (const auto& q : erasePath) {
            float t = ((q.x - A.x) * dx + (q.y - A.y) * dy) / L2;
            t = std::max(0.f, std::min(1.f, t));
            float cx = A.x + dx * t, cy = A.y + dy * t;
            float pdx = q.x - cx, pdy = q.y - cy;
            float d2 = pdx * pdx + pdy * pdy;
            if (d2 <= reach2) {
                float half = std::sqrt(std::max(0.f, reach2 - d2)) / L;
                intervals.push_back({ std::max(0.f, t - half), std::min(1.f, t + half) });
            }
        }
        std::sort(intervals.begin(), intervals.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        std::vector<std::pair<float, float>> merged;
        for (const auto& iv : intervals) {
            if (!merged.empty() && iv.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, iv.second);
            else
                merged.push_back(iv);
        }
        auto pushEdge = [&](float t0, float t1) {
            aliveEdges.push_back({ { A.x + dx * t0, A.y + dy * t0 },
                                   { A.x + dx * t1, A.y + dy * t1 } });
        };
        float cursor = 0;
        for (const auto& iv : merged) {
            if (iv.first > cursor) pushEdge(cursor, iv.first);
            cursor = std::max(cursor, iv.second);
        }
        if (cursor < 1) pushEdge(cursor, 1);
    }

    std::vector<std::vector<Pt>> frags;
    std::vector<Pt> cur;
    for (const auto& e : aliveEdges) {
        if (cur.empty()) {
            cur = { e.a, e.b };
        } else {
            Pt last = cur.back();
            if (std::abs(last.x - e.a.x) < 0.01f && std::abs(last.y - e.a.y) < 0.01f)
                cur.push_back(e.b);
            else {
                if (cur.size() >= 2) frags.push_back(cur);
                cur = { e.a, e.b };
            }
        }
    }
    if (cur.size() >= 2) frags.push_back(cur);
    return frags;
}

static std::vector<std::shared_ptr<Stroke>> SplitLineStroke(
    const Stroke& s, const std::vector<Pt>& erasePath, float reach)
{
    float dx = s.x2 - s.x1, dy = s.y2 - s.y1;
    float L2 = dx * dx + dy * dy;
    std::vector<std::shared_ptr<Stroke>> out;
    if (L2 == 0) { out.push_back(std::make_shared<Stroke>(s)); return out; }
    float L = std::sqrt(L2);
    float reach2 = reach * reach;

    std::vector<std::pair<float, float>> intervals;
    for (const auto& q : erasePath) {
        float t = ((q.x - s.x1) * dx + (q.y - s.y1) * dy) / L2;
        t = std::max(0.f, std::min(1.f, t));
        float px = q.x - (s.x1 + dx * t), py = q.y - (s.y1 + dy * t);
        float d2 = px * px + py * py;
        if (d2 <= reach2) {
            float half = std::sqrt(std::max(0.f, reach2 - d2)) / L;
            intervals.push_back({ std::max(0.f, t - half), std::min(1.f, t + half) });
        }
    }
    std::sort(intervals.begin(), intervals.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<std::pair<float, float>> merged;
    for (const auto& iv : intervals) {
        if (!merged.empty() && iv.first <= merged.back().second)
            merged.back().second = std::max(merged.back().second, iv.second);
        else
            merged.push_back(iv);
    }
    auto seg = [&](float a, float b) {
        auto f = std::make_shared<Stroke>(s);
        f->x1 = s.x1 + dx * a; f->y1 = s.y1 + dy * a;
        f->x2 = s.x1 + dx * b; f->y2 = s.y1 + dy * b;
        return f;
    };
    float cursor = 0;
    for (const auto& iv : merged) {
        if (iv.first > cursor) out.push_back(seg(cursor, iv.first));
        cursor = std::max(cursor, iv.second);
    }
    if (cursor < 1) out.push_back(seg(cursor, 1));
    return out;
}

static std::vector<std::shared_ptr<Stroke>> SplitCircleStroke(
    const Stroke& s, const std::vector<Pt>& erasePath, float reach)
{
    const int N = 120;
    std::vector<Pt> pts;
    for (int i = 0; i < N; ++i) {
        float a = (i / (float)N) * 2.f * kPi;
        pts.push_back({ s.cx + std::cos(a) * s.r, s.cy + std::sin(a) * s.r });
    }
    float reach2 = reach * reach;
    std::vector<bool> erased(N, false);
    for (int i = 0; i < N; ++i) {
        for (const auto& q : erasePath) {
            float dx = pts[i].x - q.x, dy = pts[i].y - q.y;
            if (dx * dx + dy * dy <= reach2) { erased[i] = true; break; }
        }
    }
    std::vector<std::shared_ptr<Stroke>> frags;
    std::vector<Pt> run;
    auto flush = [&]() {
        if (run.size() >= 2) {
            auto f = std::make_shared<Stroke>(s);
            f->kind = StrokeKind::Pen;
            f->pts = run;
            frags.push_back(f);
        }
        run.clear();
    };
    for (int i = 0; i < N; ++i) {
        if (!erased[i]) run.push_back(pts[i]);
        else flush();
    }
    flush();
    if (frags.size() >= 2 && !erased[0] && !erased[N - 1]) {
        auto& first = frags.front()->pts;
        auto& last = frags.back()->pts;
        first.insert(first.begin(), last.begin(), last.end());
        frags.pop_back();
    }
    return frags;
}

std::vector<std::shared_ptr<Stroke>> SplitStrokeByEraser(
    const Stroke& stroke, const std::vector<Pt>& erasePath, float radius)
{
    if (erasePath.empty()) return { std::make_shared<Stroke>(stroke) };
    float reach = radius + stroke.width / 2.f;

    if (stroke.kind == StrokeKind::Line || stroke.kind == StrokeKind::Dashed)
        return SplitLineStroke(stroke, erasePath, reach);
    if (stroke.kind == StrokeKind::Circle)
        return SplitCircleStroke(stroke, erasePath, reach);

    auto fragPts = SplitPolylineByEraser(stroke.pts, erasePath, reach);
    std::vector<std::shared_ptr<Stroke>> out;
    for (const auto& f : fragPts) {
        auto fs = std::make_shared<Stroke>(stroke);
        fs->kind = StrokeKind::Pen;
        fs->pts = f;
        out.push_back(fs);
    }
    return out;
}

std::vector<UndoEntry::EraseEntry> EraseStrokesLive(BoardState& st, const std::vector<Pt>& path, float radiusOverride)
{
    std::vector<UndoEntry::EraseEntry> entries;
    if (path.empty()) return entries;
    float radius = radiusOverride > 0.f ? radiusOverride : st.eraserRadius;

    std::vector<size_t> hitIdx;
    for (size_t i = 0; i < st.strokes.size(); ++i)
        if (StrokeIntersectsPath(*st.strokes[i], path, radius)) hitIdx.push_back(i);

    if (hitIdx.empty()) return entries;

    for (size_t idx : hitIdx) {
        entries.push_back({ st.strokes[idx],
                            SplitStrokeByEraser(*st.strokes[idx], path, radius),
                            (int)idx });
    }

    std::vector<std::shared_ptr<Stroke>> next;
    for (size_t i = 0; i < st.strokes.size(); ++i) {
        bool hit = false;
        const UndoEntry::EraseEntry* e = nullptr;
        for (const auto& en : entries) {
            if (en.orig.get() == st.strokes[i].get()) { hit = true; e = &en; break; }
        }
        if (hit) {
            for (const auto& f : e->frags) next.push_back(f);
        } else {
            next.push_back(st.strokes[i]);
        }
    }
    st.strokes = std::move(next);
    return entries;
}

void CommitEraseForPath(BoardState& st, const std::vector<Pt>& path, float radiusOverride)
{
    auto entries = EraseStrokesLive(st, path, radiusOverride);
    if (entries.empty()) return;
    UndoEntry op;
    op.type = UndoEntry::Erase;
    op.entries = std::move(entries);
    PushUndo(st, op);
}

// ---------------- 撤销 ----------------

void PushUndo(BoardState& st, const UndoEntry& op)
{
    st.undoStack.push_back(op);
    const size_t limit = 100;
    if (st.undoStack.size() > limit)
        st.undoStack.erase(st.undoStack.begin(), st.undoStack.begin() + (st.undoStack.size() - limit));
}

void Undo(BoardState& st)
{
    if (st.undoStack.empty()) return;
    UndoEntry op = st.undoStack.back();
    st.undoStack.pop_back();

    if (op.type == UndoEntry::Add) {
        st.strokes.erase(std::remove_if(st.strokes.begin(), st.strokes.end(),
            [&](const std::shared_ptr<Stroke>& s) { return s.get() == op.stroke.get(); }),
            st.strokes.end());
    } else if (op.type == UndoEntry::Erase) {
        std::set<const Stroke*> fragSet;
        for (const auto& e : op.entries)
            for (const auto& f : e.frags) fragSet.insert(f.get());
        st.strokes.erase(std::remove_if(st.strokes.begin(), st.strokes.end(),
            [&](const std::shared_ptr<Stroke>& s) { return fragSet.count(s.get()); }),
            st.strokes.end());
        std::vector<UndoEntry::EraseEntry> sorted = op.entries;
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.origIndex < b.origIndex; });
        for (const auto& e : sorted) {
            size_t idx = (size_t)std::max(0, e.origIndex);
            if (idx > st.strokes.size()) idx = st.strokes.size();
            st.strokes.insert(st.strokes.begin() + idx, e.orig);
        }
    } else if (op.type == UndoEntry::Clear) {
        st.strokes = op.snapshot;
    }
}

void ClearAll(BoardState& st)
{
    if (!st.strokes.empty()) {
        UndoEntry op;
        op.type = UndoEntry::Clear;
        op.snapshot = st.strokes;
        PushUndo(st, op);
    }
    st.strokes.clear();
    st.selected.clear();
    st.selecting = false;
    st.panning = false;
    st.panX = st.panY = 0.f;
}

// ---------------- 吸附 ----------------

SnapResult SnapToPoint(BoardState& st, float x, float y)
{
    SnapResult r;
    r.x = x; r.y = y;
    const float threshold = 15.f;

    for (const auto& s : st.strokes) {
        if (s->kind != StrokeKind::Line && s->kind != StrokeKind::Dashed) continue;
        if (DistPt({ x, y }, { s->x1, s->y1 }) < threshold)
            return { s->x1, s->y1, true };
        if (DistPt({ x, y }, { s->x2, s->y2 }) < threshold)
            return { s->x2, s->y2, true };
    }
    for (const auto& s : st.strokes) {
        if (s->kind != StrokeKind::Circle) continue;
        float dx = x - s->cx, dy = y - s->cy;
        float d = std::sqrt(dx * dx + dy * dy);
        if (d < threshold) return { s->cx, s->cy, true };
        if (std::abs(d - s->r) < threshold) {
            float a = std::atan2(dy, dx);
            return { s->cx + std::cos(a) * s->r, s->cy + std::sin(a) * s->r, true };
        }
    }
    return r;
}

void AngleSnap(const Pt& start, Pt& end)
{
    float dx = end.x - start.x, dy = end.y - start.y;
    float angleDeg = std::abs(std::atan2(dy, dx) * 180.f / kPi);
    float adjusted = angleDeg > 90 ? 180 - angleDeg : angleDeg;
    if (adjusted < 3) end.y = start.y;
    else if (adjusted > 87) end.x = start.x;
}
