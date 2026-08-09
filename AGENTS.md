# Repository Guidelines

## 项目结构与模块组织

ESP-IDF 固件代码位于 `main/`。摄像头采集逻辑放在 `camera_source.*`，WebSocket 传输放在 `ws_streamer.*`，配网功能放在 `provisioning_*`，网络配置持久化由 `wifi_cred_store.*` 负责。视频初始化和编码公共代码位于 `components/example_video_common/`。

Vue 3 与 TypeScript 前端位于 `frontend/src/`。`frontend/gzipped/` 是构建生成的压缩资源，并由 `main/CMakeLists.txt` 嵌入固件。开发板默认配置保存在 `sdkconfig.defaults.*`，Flash 分区定义在 `partitions.csv`。`managed_components/` 是组件管理器生成的第三方依赖，请勿直接修改。

## 构建、测试与开发命令

请在已加载 ESP-IDF 5.4 或更高版本环境的终端中运行：

```bash
idf.py set-target esp32p4   # 选择目标芯片
idf.py menuconfig           # 配置摄像头、网络和运行模式
idf.py build                # 编译固件及嵌入资源
idf.py -p /dev/ttyUSB0 flash monitor  # 烧录并查看串口日志
```

前端开发先执行 `cd frontend && pnpm install`。使用 `pnpm dev` 启动 Vite 开发服务器，`pnpm build` 执行类型检查和生产构建，`pnpm lint` 检查并修复代码风格。修改前端后必须运行 `pnpm compress`，更新 `frontend/gzipped/`，再重新构建固件。

## 编码风格与命名约定

C 代码遵循现有 ESP-IDF 风格：使用 4 空格缩进，左花括号不换行；函数和变量采用 `snake_case`，宏使用大写下划线形式，公开 API 应带模块前缀。头文件应与对应实现文件配套维护。

前端遵循 `frontend/.editorconfig` 和 ESLint 配置：使用 2 空格缩进、单引号、camelCase TypeScript 标识符，以及 PascalCase Vue 组件名，例如 `CameraCard.vue`。避免在功能提交中混入无关格式化改动。

## 测试规范

仓库目前没有自有的自动化测试套件。所有修改至少应通过 `idf.py build`；前端修改还应通过 `pnpm build` 和 `pnpm lint`。固件需在 Waveshare ESP32-P4-WIFI6-DEV-KIT 上验证，并在提交说明中记录 `menuconfig` 模式、摄像头组合、连接结果、串口日志和实际帧率。修改网络、NVS 或配网代码时，还应验证首次配网和长按 BOOT 重置流程。

## 提交与合并请求规范

近期提交历史多使用简短、结果导向的中文描述，例如 `提高双摄像头帧率`。每次提交只处理一个主题，使用明确的动作或结果描述，避免“更新代码”等模糊信息。

合并请求应说明行为变化、影响的硬件或运行模式、配置变更及验证过程，并关联相关 Issue。涉及界面、推流、配网或硬件问题时，应附截图或关键串口日志。禁止提交 Wi-Fi 凭据、私有地址及本机串口路径等环境专属信息。
