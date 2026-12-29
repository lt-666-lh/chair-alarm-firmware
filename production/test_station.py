import hashlib
import unittest
import zlib
import station as s


class Board:
    CHIP_NAME = 'ESP32-C3'
    IS_STUB = secure_download_mode = False
    FLASH_WRITE_SIZE = 1024

    def __init__(self):
        self.flash = bytearray(b'\xff' * 0x400000)
        self.flash[0x9000:0xa000] = b'X'*4096
        self.writes = []

    def get_flash_encryption_enabled(self): return False
    def get_secure_boot_enabled(self): return False
    def read_mac(self): return bytes(range(6))
    def flash_spi_attach(self, n): pass
    def flash_id(self): return 0x164046
    def flash_set_parameters(self, n): assert n == len(self.flash)
    def read_flash(self, addr, n): return bytes(self.flash[addr:addr+n])
    def flash_md5sum(self, addr, n): return hashlib.md5(self.read_flash(addr,n)).hexdigest()

    def flash_defl_begin(self, size, packed, addr):
        self.writes.append(addr)
        self.addr, self.data, self.packed, self.size = addr, b'', packed, size

    def flash_defl_block(self, data, seq):
        assert len(self.data) == seq * self.FLASH_WRITE_SIZE
        self.data += data
        if len(self.data) == self.packed:
            block = zlib.decompress(self.data)
            assert len(block) == self.size
            self.flash[self.addr:self.addr+self.size] = block


class Tests(unittest.TestCase):
    def test_workflow(self):
        board = Board()
        logs = []
        def use(action, num='001', key='mock-key', allow=True):
            s.operate(board, action, num, key, lambda *args: allow, logs.append)
        use('一键烧录并配置')
        start = bytes(board.flash)
        self.assertEqual(s.read_number(board.read_flash(s.IDENTITY,s.PAGE)), '001')
        self.assertEqual(start[0x9000:0xa000],b'X'*4096)
        use('写入身份','002','new-key',False)
        self.assertEqual(start,board.flash)
        board.writes.clear()
        board.flash[0x40000] ^= 1
        use('烧录固件')
        self.assertEqual(board.writes,[0x40000])
        self.assertEqual(start,board.flash)
        use('写入身份','002','new-key')
        self.assertEqual(s.read_number(board.read_flash(s.IDENTITY,s.PAGE)),'002')
        self.assertNotIn('new-key',str(logs))
        self.assertNotIn('mock-key',str(logs))

    def test_invalid(self):
        for num,key in [('','x'), ('A','x'), ('001',''), ('1'*16,'x'), ('001','a b')]:
            with self.assertRaises(s.StationError):
                s.identity(num,key)
        data = bytearray(s.identity('0'*15,'a'*128))
        self.assertEqual(s.read_number(data),'0'*15)
        data[200] ^= 1
        with self.assertRaises(s.StationError):
            s.read_number(data)
        with self.assertRaises(s.StationError):
            s.inspect_table(b'\0'*3072)


if __name__ == '__main__':
    unittest.main()

