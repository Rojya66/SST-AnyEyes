#ifndef SST_PARAMETER_STORE_H
#define SST_PARAMETER_STORE_H
#include "SstParamTypes.h"
#include "SstHardwareParameters.h"

/* 持久化载荷段索引。v4追加开关反馈时间，v5追加风扇阈值，v6按新接线保存原始位图。 */
#define SST_STORE_LEGACY_OFFSET 42U
#define SST_STORE_HARDWARE_OFFSET 50U
#define SST_STORE_SWITCH_OFFSET (SST_STORE_HARDWARE_OFFSET + SST_HARDWARE_PARAMETER_WORDS)
#define SST_STORE_FAN_OFFSET (SST_STORE_SWITCH_OFFSET + 2U)

#ifdef __cplusplus
extern "C"
{
#endif

    /*==================================================================
 * 函数功能: 查询 AnyEyes 与 DPRAM 共用参数存储服务的忙状态
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: 1 表示存储正在进行，0 表示空闲
 * 执行说明: 后台参数与遥测服务；不从 10 kHz ISR 调用，也不任意访问上位机给出的 RAM 地址。
 *================================================================*/
    uint16_t SstParameterStore_IsBusy(void);

    /*==================================================================
 * 函数功能: 每 10 ms 推进一步镜像保存，写入并提交后逐字节读回校验
 * 输入参数: 无
 * 输出参数: 推进 EEPROM 保存或读回校验，更新忙状态和最终结果。
 * 返回值: 无
 * 执行说明: 后台参数与遥测服务；不从 10 kHz ISR 调用，也不任意访问上位机给出的 RAM 地址。
 *================================================================*/
    void SstParameterStore_Service(void);

    /*==================================================================
 * 函数功能: 读取最近一次参数保存/加载的结果
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: SST_PARAM_* 结果码
 * 执行说明: 后台参数与遥测服务；不从 10 kHz ISR 调用，也不任意访问上位机给出的 RAM 地址。
 *================================================================*/
    uint16_t SstParameterStore_GetResult(void);

    /*==================================================================
 * 函数功能: 在初始化阶段尝试恢复参数并记录存储结果
 * 输入参数: 无
 * 输出参数: 恢复有效持久化参数，记录本次加载结果。
 * 返回值: 无
 * 执行说明: 后台参数与遥测服务；不从 10 kHz ISR 调用，也不任意访问上位机给出的 RAM 地址。
 *================================================================*/
    void SstParameterStore_LoadPersistent(void);
    /* 上电仅恢复 v5/v6 风扇阈值，不应用镜像中其他参数。 */
    void SstParameterStore_LoadFanThresholds(void);

    /*==================================================================
 * 函数功能: 在停机且存储空闲时执行加载，或建立异步保存镜像
 * 输入参数: load：0 请求保存，非零请求加载
 * 输出参数: 加载时恢复活动参数；保存时建立待写镜像及异步事务状态。
 * 返回值: SST_PARAM_* 操作结果
 * 执行说明: 后台参数与遥测服务；不从 10 kHz ISR 调用，也不任意访问上位机给出的 RAM 地址。
 *================================================================*/
    uint16_t SstParameterStore_Request(uint16_t load);
    /* 校验失败时返回持久化载荷中的下标，便于通讯层定位遥调字。 */
    uint16_t SstParameterStore_RequestWithError(uint16_t load, uint16_t *error_index);

    /*==================================================================
 * 函数功能: 读取本参数镜像事务正在保存的标志
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: 1表示参数镜像事务进行中，0表示空闲
 * 执行说明: 主循环调用；不在 FPGA 10 kHz ISR 内运行。
 *================================================================*/
    uint16_t SstParameterStore_IsPending(void);

#ifdef __cplusplus
}
#endif
#endif /* SST_PARAMETER_STORE_H */
