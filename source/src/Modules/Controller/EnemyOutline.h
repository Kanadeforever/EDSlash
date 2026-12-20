#ifndef EDSLASH_ENEMY_OUTLINE_H
#define EDSLASH_ENEMY_OUTLINE_H
#include <stdbool.h>

/* 在原角色绘制和前景回画之间采集像素。安装失败时可继续使用原游戏绘制。 */
bool EnemyOutline_Initialize(void);
void EnemyOutline_Shutdown(void);

#endif
