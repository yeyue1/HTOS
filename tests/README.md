# HTOS 单元测试

本目录包含 HTOS 项目的单元测试。

## 目录结构

`run_tests.py` 是 Windows/Linux 共用的唯一测试入口，会以 `-Werror` 编译并运行全部 **17 套**主机回归测试（覆盖链表、调度器与推迟节拍回放、任务与通知、可插拔调度策略 Fixed/Fair-Share/EDF、队列/信号量/嵌套与传递优先级继承互斥量/队列集、24 位事件标志组、SPSC 流/消息缓冲区、软件定时器、TLSF 动态堆与碎片自检、定长内存块池、实时延迟仪表、任务心跳看门狗、Tickless Idle、LetterShell 与 mCoreDump）。

## 使用方法

### 本地运行测试

```bash
cd tests
python run_tests.py --build        # 编译并运行全部测试
python run_tests.py --build --cc clang
python run_tests.py --clean        # 清理编译产物
```

也可继续使用 `make test` / `make clean`。从仓库根目录运行统一构建 profile 时，使用 `codex_build.toml` 中的 `host_tests_ai_guard`。

### 添加新测试

1. 创建新的测试文件 `test_yourmodule.c`。
2. 在 `run_tests.py` 的 `TEST_SPECS` 中声明测试与被测源文件。
3. 包含 `unity.h` 并使用 `RUN_TEST()` 注册用例。
4. 运行 `python tests/run_tests.py --build` 验证。

### 测试用例示例

```c
#include "unity.h"

void test_your_function(void) {
    TEST_ASSERT_EQUAL(expected, actual);
    TEST_ASSERT(condition);
    TEST_ASSERT_NULL(pointer);
}

int main(void) {
    UnityBegin("test_yourmodule.c");
    RUN_TEST(test_your_function);
    return UnityEnd();
}
```

## CI/CD 集成

测试会在 GitHub Actions 中自动运行，参见 `.github/workflows/main.yaml`：

- Linux GCC：严格警告门禁。
- Linux Clang：AddressSanitizer + UndefinedBehaviorSanitizer。
- Windows Clang：验证测试入口和代码的跨平台性。
- clang-format、clang-tidy、cppcheck：失败时直接阻断 CI。

CI 还会使用 `tests/stubs` 中的最小 CMSIS 边界对 Cortex-M 端口与内核做静态分析（`clang-format`、`clang-tidy`、`cppcheck`、HAL-free 边界扫描），并在 `feat` 分支执行 `arm-none-eabi-gcc` Debug / Release / All-Features 交叉编译矩阵（含 ROM/RAM 体积预算门禁）。
