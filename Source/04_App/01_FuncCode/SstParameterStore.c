//###########################################################################
// FILE: SstParameterStore.c
// FUNCTION: BL24C512A的v7参数镜像；兼容v1..v6加载。
//           参数表归SstParameterTable；停机判断归SstCommand。
//###########################################################################
#include <string.h>
#include "SstParameterStore.h"
#include "SstParameterTable.h"
#include "SstLegacyParameters.h"
#include "SstHardwareParameters.h"
#include "SstCommand.h"
#include "ChbDabControl.h"
#include "ChbBuildConfig.h"
#include "EEProm.H"
#include "CpuTask.h"
static uint16_t storageResult, /* storageResult：最近一次参数保存/加载的 SST_PARAM_* 结果。 */
    storagePending, /* storagePending：异步参数保存正在执行的标志。 */
    storagePosition; /* storagePosition：参数镜像写入/提交/读回校验所处的步序。 */
static uint32_t storageTickMs; /* 最近一次 EEPROM 操作完成时的毫秒读数。 */
#define SST_STORE_STEP_MS 10U
/* SST_STORE_V1_LENGTH：旧版本参数镜像长度，92字节，载荷为42字。 */
#define SST_STORE_V1_LENGTH 92U
#define SST_STORE_V2_LENGTH 108U
#define SST_STORE_V3_LENGTH 140U
#define SST_STORE_V4_LENGTH 144U
#define SST_STORE_VERSION 7U
#define SST_STORE_SNAPSHOT_WORDS (SST_STORE_FAN_OFFSET + 2U)
/* v5..v7 均为148字节，地址0180h..0213h。v7仅改变电压外环 Kp 的比例。 */
#define SST_STORE_LENGTH (8U + 2U * SST_STORE_SNAPSHOT_WORDS)
static uint8_t storageImage[SST_STORE_LENGTH]; /* 不保存启停、开关输出或临时软件保护旁路。 */

/*==================================================================
 * 函数功能: 查询 AnyEyes 与 DPRAM 共用参数存储服务的忙状态
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: 1 表示存储正在进行，0 表示空闲
 * 执行说明: 只读取当前存储状态，不访问 EEPROM。
 *================================================================*/
uint16_t SstParameterStore_IsBusy(void)
{
    return storagePending;
}

/*==================================================================
 * 函数功能: 读取本参数镜像事务正在保存的标志
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: 1表示参数镜像事务进行中，0表示空闲
 * 执行说明: 只读取当前存储状态，不访问 EEPROM。
 *================================================================*/
uint16_t SstParameterStore_IsPending(void)
{
    return storagePending;
}

/*==================================================================
 * 函数功能: 计算参数存储镜像的 CRC16，初值 FFFF、多项式 A001
 * 输入参数: data：参数镜像的起始地址，至少包含 count 个字节
 *           count：参与校验的有效字节数
 * 输出参数: 无。
 * 返回值: 16 位 CRC 校验值
 * 执行说明: 依次处理 count 个字节；调用者保证缓存及长度有效。
 *================================================================*/
static uint16_t StoreCrc(const uint8_t *data, uint16_t count)
{
    uint16_t crc = 0xFFFF, /* crc：逐字节、逐位累加的 CRC 校验状态。 */
        i, /* i：参与 CRC 校验的镜像字节索引。 */
        b; /* b：当前字节的 CRC 位循环序号，范围 0..7。 */
    for (i = 0; i < count; ++i)
    {
        crc ^= data[i];
        for (b = 0; b < 8; ++b)
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return crc;
}

/*==================================================================
 * 函数功能: 按小端顺序把一个 16 位字写入 storageImage
 * 输入参数: offset：storageImage 中低字节的偏移，offset+1 必须在镜像范围内
 *           value：待编码的 16 位参数字
 * 输出参数: storageImage 中 offset、offset+1 两字节。
 * 返回值: 无
 * 执行说明: 只修改 RAM 镜像；实际 EEPROM 写入由 Service 分步完成。
 *================================================================*/
static void StorePut(uint16_t offset, uint16_t value)
{
    storageImage[offset] = (uint8_t)value;
    storageImage[offset + 1] = (uint8_t)(value >> 8);
}

/*==================================================================
 * 函数功能: 按小端顺序从 storageImage 读取一个 16 位字
 * 输入参数: offset：storageImage 中低字节的偏移，offset+1 必须在镜像范围内
 * 输出参数: 无。
 * 返回值: 镜像中的 16 位字
 * 执行说明: 只读取 RAM 镜像；调用者保证偏移合法。
 *================================================================*/
static uint16_t StoreGet(uint16_t offset)
{
    return (uint16_t)storageImage[offset] | ((uint16_t)storageImage[offset + 1] << 8);
}

/* 旧镜像按连续的UNIT 1..14编号，新接线保留两组501各自的第8口。 */
static uint16_t StoreMoveLegacyUnits(uint16_t mask)
{
    return (mask & 0x007FU) | ((mask & 0x3F80U) << 1U);
}

static uint16_t StoreMigrateHardware(uint16_t *hardware, uint16_t *error_index)
{
    uint16_t index;
    for (index = SST_HW_FO_A_ENABLE; index <= SST_HW_FO_C_ENABLE; ++index)
    {
        if ((hardware[index] & ~0x3FFFU) != 0U)
        {
            *error_index = index;
            return SST_PARAM_RANGE;
        }
    }
    for (index = SST_HW_PM_A1; index <= SST_HW_PM_C2; ++index)
    {
        const uint16_t allowed = ((index - SST_HW_PM_A1) % 2U == 0U) ? 0x00FFU : 0x003FU;
        if ((hardware[index] & ~allowed) != 0U)
        {
            *error_index = index;
            return SST_PARAM_RANGE;
        }
    }

    for (index = SST_HW_FO_A_ENABLE; index <= SST_HW_FO_C_ENABLE; ++index)
        hardware[index] = StoreMoveLegacyUnits(hardware[index]);
    for (index = SST_HW_PM_A1; index <= SST_HW_PM_C2; index += 2U)
    {
        const uint16_t new_mask = StoreMoveLegacyUnits(hardware[index] | (hardware[index + 1U] << 8U));
        hardware[index] = new_mask & 0x00FFU;
        hardware[index + 1U] = new_mask >> 8U;
    }
    return SST_PARAM_OK;
}

/* 按已保存的段校验，旧接线只在本次读取的缓存中迁移。错误返回载荷下标。 */
static uint16_t StoreValidateAndMigrate(uint16_t *snapshot, uint16_t words, uint8_t version, uint16_t *error_index)
{
    uint16_t result = SstParameterTable_SnapshotValidateAt(snapshot, error_index);
    if (result != SST_PARAM_OK)
        return result;
    if (words >= SST_STORE_HARDWARE_OFFSET)
    {
        result = SstLegacyParameters_ValidateSnapshotAt(&snapshot[SST_STORE_LEGACY_OFFSET], error_index);
        if (result != SST_PARAM_OK)
        {
            *error_index += SST_STORE_LEGACY_OFFSET;
            return result;
        }
    }
    if (words >= SST_STORE_SWITCH_OFFSET)
    {
        uint16_t *hardware = &snapshot[SST_STORE_HARDWARE_OFFSET];
        if (version <= 5U)
            result = StoreMigrateHardware(hardware, error_index);
        if (result == SST_PARAM_OK)
            result = SstHardwareParameters_ValidateAt(hardware, error_index);
        if (result != SST_PARAM_OK)
        {
            *error_index += SST_STORE_HARDWARE_OFFSET;
            return result;
        }
    }
    if (words >= SST_STORE_FAN_OFFSET)
    {
        uint16_t switch_error = SstParameterTable_SwitchTimingError(snapshot[SST_STORE_SWITCH_OFFSET],
                                                                   snapshot[SST_STORE_SWITCH_OFFSET + 1U]);
        if (switch_error != SST_PARAM_NO_FIELD)
        {
            *error_index = SST_STORE_SWITCH_OFFSET + switch_error;
            return SST_PARAM_RANGE;
        }
    }
    if (words == SST_STORE_SNAPSHOT_WORDS)
    {
        uint16_t off = snapshot[SST_STORE_FAN_OFFSET];
        uint16_t on = snapshot[SST_STORE_FAN_OFFSET + 1U];
        if (!ChbDabControl_FanThresholdsValid(off, on))
        {
            *error_index = SST_STORE_FAN_OFFSET + ((off >= on) ? 0U : 1U);
            return SST_PARAM_RANGE;
        }
    }
    return SST_PARAM_OK;
}

/*==================================================================
 * 函数功能: 停机时读取v1..v7镜像，整幅校验通过后才恢复活动参数
 * 输入参数: error_index：输出镜像校验失败的载荷下标。
 *           fan_only：上电仅读取并应用v5..v7风扇阈值。
 * 返回值: SST_PARAM_* 操作结果
 * 执行说明: 参数镜像服务在初始化或主循环中调用。
 *================================================================*/
static uint16_t StoreLoad(uint16_t *error_index, uint16_t fan_only)
{
    uint16_t i, /* i：镜像读取及快照解码的索引。 */
        result, /* result：现代及原保护/预充快照的整体校验结果。 */
        length, /* length：由已识别版本决定的合法镜像字节数。 */
        words; /* 本次合法版本的载荷字数：42、50、66、68或70。 */
    uint16_t snapshot[SST_STORE_SNAPSHOT_WORDS]; /* 全幅解码缓存；校验前不写活动参数。 */
    uint8_t version;
    if (SstCommand_IsStopped() == 0U)
        return SST_PARAM_BUSY;
    /* 带状态的连续读取：NACK必须失败，不能把旧缓存或FF当作有效参数。
     * 先识别固定版本及长度；不使用EEPROM中的任意长度作为缓存边界。 */
    if (r_eeprom_section_read(6U, 0U, 6U, storageImage) != VALIDFLAG)
        return SST_PARAM_STORAGE;
    if (storageImage[0] != 0x53 || storageImage[1] != 0x54)
        return SST_PARAM_STORAGE;
    version = storageImage[2];
    if (version == 1U && storageImage[3] == SST_STORE_V1_LENGTH)
    {
        length = SST_STORE_V1_LENGTH;
        words = SST_STORE_LEGACY_OFFSET;
    }
    else if (version == 2U && storageImage[3] == SST_STORE_V2_LENGTH)
    {
        length = SST_STORE_V2_LENGTH;
        words = SST_STORE_HARDWARE_OFFSET;
    }
    else if (version == 3U && storageImage[3] == SST_STORE_V3_LENGTH)
    {
        length = SST_STORE_V3_LENGTH;
        words = SST_STORE_SWITCH_OFFSET;
    }
    else if (version == 4U && storageImage[3] == SST_STORE_V4_LENGTH)
    {
        length = SST_STORE_V4_LENGTH;
        words = SST_STORE_FAN_OFFSET;
    }
    else if ((version >= 5U && version <= SST_STORE_VERSION) && storageImage[3] == SST_STORE_LENGTH)
    {
        length = SST_STORE_LENGTH;
        words = SST_STORE_SNAPSHOT_WORDS;
    }
    else
        return SST_PARAM_STORAGE;
    if (fan_only && words < SST_STORE_SNAPSHOT_WORDS)
        return SST_PARAM_OK; /* 旧镜像无风扇阈值，沿用上电默认值。 */
    if (r_eeprom_section_read(6U, 6U, (uint8_t)(length - 6U), &storageImage[6]) != VALIDFLAG)
        return SST_PARAM_STORAGE;
    if (StoreGet((uint16_t)(length - 2U)) != StoreCrc(storageImage, (uint16_t)(length - 2U)))
        return SST_PARAM_STORAGE;
    /* 任一段非法，整幅镜像均不生效；包括PM、FO、FB等接线/保护字段。 */
    for (i = 0; i < words; ++i)
        snapshot[i] = StoreGet((uint16_t)(6 + 2 * i));
    result = StoreValidateAndMigrate(snapshot, words, version, error_index);
    if (result != SST_PARAM_OK)
        return result;

    if (!fan_only)
    {
        SstParameterTable_SnapshotApply(snapshot, (version >= 7U) ?
                                        SST_VOLTAGE_KP_EXTENDED_ENCODING : SST_VOLTAGE_KP_LEGACY_ENCODING);
        if (words >= SST_STORE_HARDWARE_OFFSET)
            SstLegacyParameters_ApplySnapshot(&snapshot[SST_STORE_LEGACY_OFFSET]);
        if (words >= SST_STORE_SWITCH_OFFSET)
            SstHardwareParameters_Apply(&snapshot[SST_STORE_HARDWARE_OFFSET]);
        g_chb_dab_params.switch_stable_10ms = (words >= SST_STORE_FAN_OFFSET) ?
            snapshot[SST_STORE_SWITCH_OFFSET] : SST_SWITCH_FEEDBACK_STABLE_10MS;
        g_chb_dab_params.switch_timeout_10ms = (words >= SST_STORE_FAN_OFFSET) ?
            snapshot[SST_STORE_SWITCH_OFFSET + 1U] : SST_SWITCH_ACTION_TIMEOUT_10MS;
    }

    g_chb_dab_params.fan_off_count = (words == SST_STORE_SNAPSHOT_WORDS) ?
        snapshot[SST_STORE_FAN_OFFSET] : CHB_FAN_OFF_COUNT_DEFAULT;
    g_chb_dab_params.fan_on_count = (words == SST_STORE_SNAPSHOT_WORDS) ?
        snapshot[SST_STORE_FAN_OFFSET + 1U] : CHB_FAN_ON_COUNT_DEFAULT;
    g_chb_dab_command.fan_config_apply = 1U;
    return SST_PARAM_OK;
}

/*==================================================================
 * 函数功能: 在停机且存储空闲时执行加载，或建立异步保存镜像
 * 输入参数: load：0 请求保存，非零请求加载
 * 输出参数: 加载时恢复活动参数；保存时建立 storageImage 并置 storagePending，不立即写 EEPROM。
 * 返回值: SST_PARAM_* 操作结果
 * 执行说明: 参数镜像服务在初始化或主循环中调用。
 *================================================================*/
uint16_t SstParameterStore_Request(uint16_t load)
{
    uint16_t error_index;
    return SstParameterStore_RequestWithError(load, &error_index);
}

uint16_t SstParameterStore_RequestWithError(uint16_t load, uint16_t *error_index)
{
    uint16_t i, /* i：参数快照、原保护/预充项及镜像遍历索引。 */
        result; /* result：完整保存快照的范围校验结果。 */
    uint16_t snapshot[SST_STORE_SNAPSHOT_WORDS];
    *error_index = SST_PARAM_NO_FIELD;
    if ((SstParameterStore_IsBusy() != 0U) || (SstCommand_IsStopped() == 0U))
        return SST_PARAM_BUSY;
    if (load != 0U)
    {
        storageResult = StoreLoad(error_index, 0U);
        return storageResult;
    }
    for (i = 0U; i < SST_STORE_LEGACY_OFFSET; ++i)
        snapshot[i] = SstParameterTable_SnapshotRead(i, SST_VOLTAGE_KP_EXTENDED_ENCODING);
    for (i = 0U; i < SST_LEGACY_PARAMETER_COUNT; ++i)
        snapshot[SST_STORE_LEGACY_OFFSET + i] = SstLegacyParameters_Read(i);
    SstHardwareParameters_Read(&snapshot[SST_STORE_HARDWARE_OFFSET]);
    snapshot[SST_STORE_SWITCH_OFFSET] = g_chb_dab_params.switch_stable_10ms;
    snapshot[SST_STORE_SWITCH_OFFSET + 1U] = g_chb_dab_params.switch_timeout_10ms;
    snapshot[SST_STORE_FAN_OFFSET] = g_chb_dab_params.fan_off_count;
    snapshot[SST_STORE_FAN_OFFSET + 1U] = g_chb_dab_params.fan_on_count;
    result = StoreValidateAndMigrate(snapshot, SST_STORE_SNAPSHOT_WORDS, SST_STORE_VERSION, error_index);
    if (result != SST_PARAM_OK)
        return result;
    memset(storageImage, 0, sizeof(storageImage));
    storageImage[0] = 0x53;
    storageImage[1] = 0x54;
    storageImage[2] = SST_STORE_VERSION;
    storageImage[3] = SST_STORE_LENGTH;
    for (i = 0; i < SST_STORE_SNAPSHOT_WORDS; ++i)
        StorePut((uint16_t)(6 + 2 * i), snapshot[i]);
    StorePut(SST_STORE_LENGTH - 2U, StoreCrc(storageImage, SST_STORE_LENGTH - 2U));
    storagePending = 1;
    storagePosition = 0;
    storageResult = SST_PARAM_BUSY;
    storageTickMs = SstBoard_GetTick1ms() - SST_STORE_STEP_MS;
    return SST_PARAM_OK;
}

/*==================================================================
 * 函数功能: 按毫秒时钟分步保存镜像：先使旧镜像无效，写入并提交后逐字节读回校验
 * 输入参数: 无
 * 输出参数: 更新 EEPROM 镜像、storagePosition、storagePending 和 storageResult。
 * 返回值: 无
 * 执行说明: 参数镜像服务在初始化或主循环中调用。
 *================================================================*/
void SstParameterStore_Service(void)
{
    uint16_t offset; /* offset：本拍写入或读回的镜像字节偏移。 */
    uint8_t value, /* value：本拍写入 EEPROM 的单字节值。 */
        ok; /* ok：EEPROM 单字节写入的 VALIDFLAG/INVALIDFLAG 结果。 */
    if ((storagePending == 0U) || ((uint32_t)(SstBoard_GetTick1ms() - storageTickMs) < SST_STORE_STEP_MS))
        return;
    if (SstCommand_IsStopped() == 0U)
    {
        storagePending = 0;
        storageResult = SST_PARAM_BUSY;
        return;
    }
    /* 先清除魔数，写完其余字节后恢复魔数，再逐字节读回校验。
     * 从上一笔事务完成时计时，避免横跨节拍边界的访问落在 EEPROM 的内部写周期内。 */
    if (storagePosition == 0)
    {
        offset = 0;
        value = 0;
    }
    else if (storagePosition < SST_STORE_LENGTH)
    {
        offset = storagePosition;
        value = storageImage[offset];
    }
    else if (storagePosition == SST_STORE_LENGTH)
    {
        offset = 0;
        value = storageImage[0];
    }
    else
    {
        offset = (uint16_t)(storagePosition - SST_STORE_LENGTH - 1);
        ok = r_eeprom_section_read((uint8_t)(6U + offset / 64U), (uint8_t)(offset % 64U), 1U, &value);
        if ((ok != VALIDFLAG) || (value != storageImage[offset]))
        {
            storagePending = 0;
            storageResult = SST_PARAM_STORAGE;
            return;
        }
        storageTickMs = SstBoard_GetTick1ms();
        ++storagePosition;
        if (offset == SST_STORE_LENGTH - 1)
        {
            storagePending = 0;
            storageResult = SST_PARAM_OK;
        }
        return;
    }
    ok = r_eeprom_byte_write((uint8_t)(6 + offset / 64), (uint8_t)(offset % 64), value);
    if (ok != VALIDFLAG)
    {
        storagePending = 0;
        storageResult = SST_PARAM_STORAGE;
        return;
    }
    storageTickMs = SstBoard_GetTick1ms();
    ++storagePosition;
}

/*==================================================================
 * 函数功能: 读取最近一次参数保存/加载的结果
 * 输入参数: 无
 * 输出参数: 无。
 * 返回值: SST_PARAM_* 结果码
 * 执行说明: 只读取当前存储状态，不访问 EEPROM。
 *================================================================*/
uint16_t SstParameterStore_GetResult(void)
{
    return storageResult;
}

/*==================================================================
 * 函数功能: 在初始化阶段尝试恢复参数并记录存储结果
 * 输入参数: 无
 * 输出参数: 恢复有效持久化参数，并将加载结果记录到 storageResult。
 * 返回值: 无
 * 执行说明: 参数镜像服务在初始化或主循环中调用。
 *================================================================*/
void SstParameterStore_LoadPersistent(void)
{
    uint16_t error_index = SST_PARAM_NO_FIELD;
    storageResult = StoreLoad(&error_index, 0U);
}

void SstParameterStore_LoadFanThresholds(void)
{
    uint16_t error_index = SST_PARAM_NO_FIELD;
    storageResult = StoreLoad(&error_index, 1U);
}
