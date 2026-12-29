"""ESP32-C3 4 MB production station, ESP-Prog UART, esptool 4.12."""
import hashlib
import io
import re
import time
import sys
import zlib
from pathlib import Path

import esptool
import serial
from esp_idf_nvs_partition_gen import nvs_partition_gen as nvs

IDENTITY = 0x12000
PAGE = 4096
BUILD = (Path(sys._MEIPASS) if getattr(sys, 'frozen', False) else Path(__file__).resolve().parent.parent) / 'build'
PARTS = [(0x20000, 'chair_alarm.bin'), (0, 'bootloader/bootloader.bin'),
         (0x8000, 'partition_table/partition-table.bin'), (0xf000, 'ota_data_initial.bin')]


class StationError(Exception):
    pass


def identity(number, secret):
    if not re.fullmatch('[0-9]{1,15}', number):
        raise StationError('编号须为 1 至 15 位数字，保留前导零')
    if not re.fullmatch('[!-~]{1,128}', secret):
        raise StationError('请填写后台签名密钥，最多 128 个可见 ASCII 字符，不含空格')
    buf = io.BytesIO()
    with nvs.nvs_open(buf, PAGE, nvs.Page.VERSION2, read_only=True) as handle:
        nvs.write_entry(handle, 'device', 'namespace', '', '')
        nvs.write_entry(handle, 'number', 'data', 'string', number)
        nvs.write_entry(handle, 'secret', 'data', 'string', secret)
    raw = buf.getvalue()
    if len(raw) != PAGE:
        raise StationError('身份镜像长度错误')
    return raw


def read_number(raw):
    if raw == b'\xff' * PAGE:
        return None
    # 本工具固定顺序写两个字符串，编号只占一个数据槽。整页重建核验版本、布局及 CRC。
    number = raw[128:160].split(b'\0')[0]
    secret = raw[192:352].split(b'\0')[0]
    if (re.fullmatch(b'[0-9]{1,15}', number) and re.fullmatch(b'[!-~]{1,128}', secret)
            and identity(number.decode(), secret.decode()) == raw):
        return number.decode()
    raise StationError('身份页内容未知或损坏，拒绝自动覆盖')


def inspect_table(raw):
    if raw == b'\xff' * len(raw):
        return '空白'
    import struct
    layout = {}
    for pos in range(0, len(raw), 32):
        if raw[pos:pos+2] == b'\xeb\xeb':
            if raw[pos+16:pos+32] != hashlib.md5(raw[:pos]).digest():
                raise StationError('分区表校验失败')
            break
        magic, typ, sub, addr, size, name, flags = struct.unpack_from('<HBBII16sI', raw, pos)
        if magic != 0x50aa or addr in layout:
            raise StationError('不支持的分区表')
        layout[addr] = (size, name.rstrip(b'\0'), typ, sub, flags)
    else:
        raise StationError('未发现分区表校验记录')
    legacy = {0x9000:(0x6000,b'nvs',1,2,0), 0xf000:(0x2000,b'otadata',1,0,0),
              0x11000:(0x1000,b'phy_init',1,1,0), 0x20000:(0x180000,b'ota_0',0,16,0),
              0x1a0000:(0x180000,b'ota_1',0,17,0), 0x320000:(0xe0000,b'event_store',1,2,0)}
    if layout == legacy:
        return '旧版'
    if layout == legacy | {IDENTITY:(PAGE,b'identity',1,2,2)}:
        return '通用版'
    raise StationError('分区布局不兼容，未写入')


def images():
    files = [(addr, (BUILD / path).read_bytes()) for addr, path in PARTS]
    if inspect_table(files[2][1]) != '通用版':
        raise StationError('请先编译通用固件')
    for (_, data), limit in zip(files, (0x180000, 0x8000, PAGE, 0x2000)):
        if not data or len(data) > limit:
            raise StationError('固件文件大小超出分区')
    return files


def program(esp, offset, data, log):
    # 128 KiB 分段，重跑时跳过已经校验一致的块。
    for i in range(0, len(data), 0x20000):
        part = data[i:i+0x20000]
        addr = offset + i
        digest = hashlib.md5(part).hexdigest()
        if esp.flash_md5sum(addr, len(part)) != digest:
            packed = zlib.compress(part, 9)
            esp.flash_defl_begin(len(part), len(packed), addr)
            step = esp.FLASH_WRITE_SIZE
            for seq, j in enumerate(range(0, len(packed), step)):
                esp.flash_defl_block(packed[j:j+step], seq)
            if esp.flash_md5sum(addr, len(part)) != digest:
                raise StationError(f'地址 {addr:#x} 写入校验失败，请勿复位')
        log(f'{addr:#08x}  校验通过')
    if esp.flash_md5sum(offset, len(data)) != hashlib.md5(data).hexdigest():
        raise StationError('整段回读不一致，请勿复位')


def operate(esp, action, number, secret, confirm, log, expected=None):
    if esp.CHIP_NAME != 'ESP32-C3' or esp.IS_STUB or esp.secure_download_mode:
        raise StationError('请用 ESP32-C3 普通 ROM 下载模式')
    if esp.get_flash_encryption_enabled() or esp.get_secure_boot_enabled():
        raise StationError('不支持已启用 Flash 加密或安全启动的设备')
    mac = bytes(esp.read_mac()).hex(':')
    if expected and mac != expected:
        raise StationError('重连后设备已变化，已停止')
    esp.flash_spi_attach(0)
    if esp.flash_id() >> 16 != 0x16:
        raise StationError('仅支持 4 MB Flash')
    esp.flash_set_parameters(0x400000)
    kind = inspect_table(esp.read_flash(0x8000, 0xc00))
    current = esp.read_flash(IDENTITY, PAGE)
    old = read_number(current)
    log(f'ESP32-C3  ·  {mac}  ·  {kind}  ·  编号 {old or "未写入独立身份"}')
    if action == '读取编号':
        return
    if action == '写入身份' and kind != '通用版':
        raise StationError('新板或旧版请先选“一键烧录并配置”')
    if action == '烧录固件' and not old:
        raise StationError('未写入独立身份，请使用“一键烧录并配置”')
    target = current if action == '烧录固件' else identity(number, secret)
    files = [] if action == '写入身份' else images()
    note = '更新程序并切回 OTA_0，保留用户 NVS。' if files else '仅写入身份分区。'
    if old and target != current:
        note += f'\n将覆盖已有身份 {old}，旧密钥不会备份。请先保存原密钥。'
    if not confirm(mac, old, read_number(target), note):
        log('已取消，设备未改动')
        return
    if target != current:
        program(esp, IDENTITY, target, log)
    for addr, data in files:
        program(esp, addr, data, log)
    if esp.read_flash(IDENTITY, PAGE) != target:
        raise StationError('身份回读校验失败')
    log('完成，身份复核通过。请点按 SW2 复位。')


def run(port, action, number, secret, ask, log):
    approved = None
    def confirm(mac, old, new, note):
        nonlocal approved
        if approved is None:
            if not ask(mac, old, new, note):
                return False
            approved = mac
        return True
    for attempt in range(3):
        try:
            with serial.Serial(port, 115200, timeout=3) as link:
                esp = esptool.detect_chip(link, connect_mode='no_reset', connect_attempts=5)
                operate(esp, action, number, secret, confirm, log, approved)
            return
        except (serial.SerialException, esptool.FatalError, StopIteration, TimeoutError):
            if attempt == 2:
                raise StationError('串口通信失败。检查接线、串口占用及下载模式，重试原操作。') from None
            log('串口无响应，正在重连…')
            time.sleep(0.6)

