# 开发说明与模板来源

原 README 是 LeviLamina Mod Template 的说明。本页保留其中仍有用的构建和贡献内容，项目介绍改由根 README 提供。

本项目由 LeviMC/LiteLDev 模板起步。继续开发时：

1. 在 xmake.lua 指定正确的模组名与 LeviLamina 版本。
2. 在 src/ 中编写代码，保持 manifest 与实际 DLL 名一致。
3. 使用 Windows x64 Release 配置构建；本项目固定使用 clang-cl。
4. 构建成功后的安装目录在 bin/LinkBackend/。
5. 修改或复用代码前阅读仓库 LICENSE 与第三方声明。

原模板的贡献约定继续适用：问题通过 Issue 提出，接受 PR。提交问题时补充 BDS、LeviLamina、客户端版本以及复现和脱敏日志。

仓库现有 LICENSE 为 CC0-1.0（LeviMC/LiteLDev 模板）；本轮未变更许可证。BDS、LeviLamina 与其他依赖各自的许可证不会因模板许可证而改变。
