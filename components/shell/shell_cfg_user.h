#ifndef SHELL_CFG_USER_H
#define SHELL_CFG_USER_H

#include "httask.h"

/* 使用静态命令表，不修改只读链接脚本中的段定义。 */
#define SHELL_USING_CMD_EXPORT 0

/* 关闭依赖 vsnprintf / vsscanf / malloc 的扩展特性，保持零 printf 与零堆占用。 */
#define SHELL_PRINT_BUFFER 0
#define SHELL_SCAN_BUFFER 0
#define SHELL_USING_FUNC_SIGNATURE 0
#define SHELL_SUPPORT_ARRAY_PARAM 0
#define SHELL_USING_COMPANION 0

/* 任务运行方式与交互体验 */
#define SHELL_TASK_WHILE 1
#define SHELL_PARAMETER_MAX_NUMBER 6
#define SHELL_HISTORY_MAX_NUMBER 3
#define SHELL_MAX_NUMBER 1
#define SHELL_SHOW_INFO 0
#define SHELL_CLS_WHEN_LOGIN 0
#define SHELL_QUICK_HELP 1

#define SHELL_ENTER_CR 1
#define SHELL_ENTER_LF 1
#define SHELL_ENTER_CRLF 0

#define SHELL_HELP_LIST_USER 0
#define SHELL_HELP_LIST_VAR 0
#define SHELL_HELP_LIST_KEY 0

#define SHELL_MALLOC(size) 0
#define SHELL_FREE(obj) 0

#define SHELL_USING_LOCK 1

#define SHELL_GET_TICK() ((int)xTickCount)

#define SHELL_DEFAULT_USER "root"
#define SHELL_DEFAULT_USER_PASSWORD ""

#endif /* SHELL_CFG_USER_H */
