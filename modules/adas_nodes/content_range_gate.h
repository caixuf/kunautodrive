#ifndef CONTENT_RANGE_GATE_H
#define CONTENT_RANGE_GATE_H

/**
 * 内容量程门单源（⑫ R4）：tracker / prediction / fusion GPS 门共用的
 * 物理量程只在此定义一份，各节点以本地宏别名引用。旧实现三处各写
 * 一份字面量、注释宣称「同口径」靠人肉对齐，改一处漏两处即漂移
 * （两席 R3 G2）。航向分弧度/角度两口径，命名带单位不许混用。
 */
#define GATE_EGO_POS_MAX_M        1.0e6  /* 世界坐标 |x|,|y| 上限 */
#define GATE_EGO_SPEED_MIN_MPS    (-5.0) /* 倒车小负值合法 */
#define GATE_EGO_SPEED_MAX_MPS    55.0
#define GATE_HEADING_ABS_MAX_RAD  100.0  /* 容忍累积角、拒离谱值 */
#define GATE_GPS_HEADING_ABS_MAX_DEG 720.0
#define GATE_OBJ_POS_MAX_M        1000.0 /* 车体系位置 */
#define GATE_OBJ_VEL_MAX_MPS      100.0  /* 相对速度 */
#define GATE_OBJ_Z_MAX_M          100.0
#define GATE_OBJ_DIM_MAX_M        50.0   /* 尺寸合法域 [0, 50]，0=未填 */
#define GATE_CONFIDENCE_MIN       0.0
#define GATE_CONFIDENCE_MAX       1.0

#endif /* CONTENT_RANGE_GATE_H */
