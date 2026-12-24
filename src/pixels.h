#pragma once
#include <string>

namespace henji {

// 取走最近一次导出模块读到的像素（格式见 README），没有则为空。只在主线程使用。
std::string TakeCapture();

}  // namespace henji
