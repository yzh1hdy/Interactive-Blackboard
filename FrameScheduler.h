// FrameScheduler.h : 帧调度：QPC 动画时钟、脏标记合并、帧延迟等待集成
#pragma once

#include "framework.h"
#include <cstdint>

// 单调动画时钟（QPC）。所有动画按绝对时间求值，丢帧后按真实时间追赶，不漂移。
namespace FrameClock
{
    void Init();
    // 自进程启动以来的毫秒数（单调）
    double NowMs();
    // 自进程启动以来的秒数（单调，高精度）
    double NowSec();
}

// 脏资源类别：帧请求合并时按位累积，渲染端据此决定重建哪些图层
enum DirtyFlags : unsigned
{
    Dirty_None        = 0,
    Dirty_Strokes     = 1 << 0,  // 已提交笔迹层
    Dirty_Live        = 1 << 1,  // 进行中笔画层
    Dirty_Ui          = 1 << 2,  // 工具栏/菜单静态内容
    Dirty_Anim        = 1 << 3,  // 动画（滑块/菜单位移/透明度/清空/淡入淡出）
    Dirty_Background  = 1 << 4,  // 背景/透明模式切换
    Dirty_Surface     = 1 << 5,  // 窗口尺寸/DPI/显示器变化：需重建资源后全帧刷新
    Dirty_All         = 0xFFFFFFFFu
};

// 动画源：由调用方登记/注销；只要任一源处于活动状态，调度器就持续请求帧。
// 动画结束必须立即注销——没有活动动画且没有脏标记时，帧提交降为 0。
class FrameScheduler
{
public:
    // 帧请求合并：同一消息泵周期内多次调用只产生一帧
    void RequestFrame(unsigned flags = Dirty_All) { m_dirty |= flags; }
    unsigned ConsumeDirty()
    {
        unsigned d = m_dirty;
        m_dirty = Dirty_None;
        return d;
    }
    unsigned PeekDirty() const { return m_dirty; }
    // 输入帧已经通过低延迟路径单独提交时，只清除已提交的类别，
    // 保留同一消息批次中随后到达的 UI/动画等其他脏标记，避免紧接着重复渲染。
    void ClearDirty(unsigned flags) { m_dirty &= ~flags; }

    // 动画源登记（幂等）。active=false 表示动画已结束。
    void SetAnimationActive(unsigned id, bool active)
    {
        if (active) m_activeAnims |= (1u << id);
        else m_activeAnims &= ~(1u << id);
    }
    bool AnimationActive(unsigned id) const { return (m_activeAnims & (1u << id)) != 0; }
    bool AnyAnimationActive() const { return m_activeAnims != 0; }

    // 是否需要渲染并提交一帧：有脏内容或有可见动画在推进
    bool NeedsFrame() const { return m_dirty != Dirty_None || m_activeAnims != 0; }

    // 目标帧间隔（当前显示器的活动刷新模式），由主程序在显示器变化时更新。
    // 使用有理数表示非整数刷新率（59.94Hz 等），不取整为毫秒。
    void SetFrameInterval(double numerator, double denominator)
    {
        if (denominator <= 0.0 || numerator <= 0.0) {
            m_frameMs = 1000.0 / 60.0;
        } else {
            m_frameMs = 1000.0 * denominator / numerator;
        }
    }
    double FrameIntervalMs() const { return m_frameMs; }

    // 提交节流：QPC + 可等待高精度定时器，将显示器刷新率作为目标上限。
    // 计算下一次允许提交的截止时刻；不保证物理 VSync，也不要求无内容时持续提交。
    // 计算下一次允许提交的截止时刻；不保证物理 VSync，仅限制提交速率。
    bool ThrottleDue() const;
    // 距下一帧截止时刻的剩余毫秒（≤0 表示已到期），用于定时器精确睡到截止点
    double RemainingMs() const;
    void MarkPresented();

    void Reset()
    {
        m_dirty = Dirty_None;
        m_activeAnims = 0;
    }

private:
    unsigned m_dirty = Dirty_None;
    unsigned m_activeAnims = 0;
    double m_frameMs = 1000.0 / 60.0;
    LARGE_INTEGER m_lastPresentQpc{ 0, 0 };
};
