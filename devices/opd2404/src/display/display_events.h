#pragma once
#include <cerrno>
#include <cstdint>
#include <mutex>
#include <vector>

// Copy both fields together. The HDI callback can reenter the VDI.
template<typename F> class Listener {
 std::mutex lock;
 F fn=nullptr;
 void* cookie=nullptr;
public:
 int32_t set(F f,void* data){
  if(!f)return -EINVAL;
  std::lock_guard<std::mutex> guard(lock);
  fn=f;cookie=data;return 0;
 }
 template<typename... A> bool send(const A&... args){
  F f;void* data;
  {std::lock_guard<std::mutex> guard(lock);f=fn;data=cookie;}
  if(!f)return false;
  f(args...,data);return true;
 }
};

static Listener<RefreshCallback> refreshListener;
static Listener<HwcEventCallback> hwcListener;
extern "C" int32_t RegRefreshCallback(RefreshCallback cb,void* data){
 trace_call("RS.regRefresh");
 return refreshListener.set(cb,data);
}
extern "C" int32_t RegHwcEventCallback(HwcEventCallback cb,void* data){
 trace_call("RS.regEvent");
 return hwcListener.set(cb,data);
}
// The virtual connector has no vendor-specific events. Forward only actual
// notifications supplied by a backend, never invent event numbers.
[[maybe_unused]] static bool forwardHwc(uint32_t dev,uint32_t event,const std::vector<int32_t>& values){
 return hwcListener.send(dev,event,values);
}
static void refresh_output(uint32_t dev){
 trace_call(refreshListener.send(dev)?"RS.refreshed":"RS.noRefresh");
}
