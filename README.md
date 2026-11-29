# LinkBackend

[CrossLink](https://github.com/CrossLinkMC/CrossLink) 的 BDS 侧 LeviLamina 模组，负责连接网关控制通道、绑定网关传递的玩家身份，并在服务器线程协作完成切服。网关侧搭配 [CrossLinkTransfer](https://github.com/CrossLinkMC/CrossLinkTransfer)。

## 组成与完成度

- `src/agent/`：TCP / JSON Lines 客户端、心跳、重连与双向请求。
- `src/api/LinkBackendApi.h`：供其他 LeviLamina 模组使用的代理 API。
- `src/mod/LinkBackend.*`：生命周期、配置、身份传递及 cltransfer 命令。
- `src/mod/Handoff.*`：准备、保存释放、绑定、加载确认与提交。

当前仅面向 **Windows x64 / BDS 1.26.60.6 / LeviLamina 26.60.9** 进行实测。核心切服、背包、游戏模式、下界及返回大厅已确认正常，但仍是预览版，尚未完成高并发和复杂模组兼容验证；不提供跨服背包/经济同步。

## 安装与使用

组合预发布包只在 [CrossLink Releases](https://github.com/CrossLinkMC/CrossLink/releases) 提供。自行安装匹配的 BDS 和 LeviLamina，将完整 `LinkBackend/` 放到每个后端的 `mods/LinkBackend/`。

复制包内 `config/config.example.json` 为 `config/config.json`，编辑：

- gatewayHost / gatewayPort：网关控制地址，默认 127.0.0.1:31920。
- token：与网关 control.token 相同的随机令牌。
- serverId：与网关 servers[].id 相同；每个后端不同。
- xuidCarrierPrefix / deviceCarrierPrefix：与 CrossLinkTransfer 保持一致。

模组也会在首次加载时生成默认配置；占位令牌必须修改。后端设置 transport=nethernet、online-mode=false、client-side-chunk-generation-enabled=false；同机多个 BDS 分别使用独立 TCP 信令端口和 UDP 媒体端口。网关配置和部署拓扑见 CrossLink 首页。

OP 或控制台执行：

```text
cltransfer <玩家选择器> <服务器标签>
cltransfer @s survival
cltransfer @a lobby
```

控制台使用玩家名或 @a；标签由网关同步并排除当前服。不需要再安装 LinkTransfer。

**安全边界：** 后端离线登录信任网关的身份传递，因此必须限制后端游戏端口只接受网关访问。控制令牌不得公开；跨机器控制通道应放在可信内网或 VPN，当前不默认提供 TLS。

## Release 编译

需要 Windows x64、xmake 3.x、Visual Studio C++ 工具与 Windows SDK，以及 **clang-cl**。不要使用 MSYS2 GCC，也不要将其头文件目录混入 PATH。

```powershell
xmake f -p windows -a x64 -m release -y --toolchain=clang-cl
xmake -y
```

xmake 自动安装 LeviLamina 26.60.9、levibuildscript、nlohmann_json 及其依赖。产物在 `build/windows/x64/release/`，可安装目录在 `bin/LinkBackend/`；Release 可包含 PDB 符号文件。

## 依赖、来源与贡献

使用 LeviLamina、levibuildscript、nlohmann_json，以及 Windows Winsock/BCrypt。LeviLamina 的 fmt、leveldb、snappy、symbolprovider 等构建依赖由 xmake 管理；许可证清单随组合包提供。

项目基于 LeviMC/LiteLDev 模板，保留仓库现有 CC0-1.0 许可证；模板使用及贡献约定整理于 [开发说明](docs/DEVELOPMENT.md)。前期控制面与切服思路参考作者的 [meshgate-agent](https://github.com/xianyubb/meshgate-agent)。

欢迎提交 Issue / PR，请附完整版本、复现步骤和脱敏日志。BDS 接口并非全部导出；新增接口应先确认可编译/链接，不使用猜测偏移。请勿提交真实配置、令牌、私钥或世界数据。

[更新日志](docs/CHANGELOG.md)。
