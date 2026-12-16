#pragma once

// 初始化虚拟资源层（读取 ZD_PACK_OVERLAY 环境变量并安装路径拦截 Hook）。
// 在 DllMain / constructor 中尽早调用，确保 FXServer 首次扫描 resources/ 与读取 server.cfg 前生效。
void InitPackOverlayHooks();

// 返回是否需要跳过沙盒补丁（当 ZD_DISABLE_SANDBOX=0 时仅启用虚拟资源层）。
bool ShouldApplySandboxBypass();
