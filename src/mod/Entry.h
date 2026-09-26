#pragma once

#include "ll/api/event/ListenerBase.h"
#include "ll/api/mod/NativeMod.h"

namespace Stipuleroo {

class Entry {
public:
    static Entry& getInstance();

    Entry() : mSelf(*ll::mod::NativeMod::current()) {}

    [[nodiscard]] ll::mod::NativeMod& getSelf() const { return mSelf; }

    bool load();
    bool enable();
    bool disable();
    bool unload();

private:
    ll::mod::NativeMod&        mSelf;
    ll::event::ListenerPtr mJoinLevelListener; // ClientJoinLevelEvent: 状态复位
    ll::event::ListenerPtr mClientCmdListener; // ClientCommandRegisterEvent: (重新)注册命令
    ll::event::ListenerPtr mTickListener;      // ClientLevelTickEvent: 心跳诊断 + 注册兜底
    ll::event::ListenerPtr mDieListener;
    ll::event::ListenerPtr mExitLevelListener;
    // 快捷键：**一个监听器**分发全部功能（功能表见 Features.h，/am 的三个模式键在 AutoMouse.cpp）
    ll::event::ListenerPtr mHotkeyListener;
};

} // namespace Stipuleroo
