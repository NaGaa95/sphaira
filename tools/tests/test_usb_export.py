import sys, os
sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), '..')))

import tempfile
import unittest
import crc32c

from usb_common import CMD_EXPORT, CMD_QUIT, RESULT_OK, RESULT_ERROR, RESULT_FLAG_SKIP

class FakeUsb:
	def __init__(self, files=None, report_size=True, short_by=0):
		# files: list of tuples (filename: str, data: bytes)
		self.files = files or [("testfile.bin", b"testdata")]
		# report_size: send the file size with the export command, like the switch does.
		self.report_size = report_size
		# short_by: send this many bytes less than the size reported, like a cancelled export.
		self.short_by = short_by
		self._cmd_index = 0
		self._file_index = 0
		self._data_index = 0
		self.results = []
		self.result_packets = []
		self._reading_filename = True
		self._reading_data = False
		self._current_data = b""
		self._current_data_offset = 0
		self._current_data_sent = 0
		self._current_file = None
		self._send_data_header_calls = 0

	def wait_for_connect(self):
		pass

	def get_send_header_ex(self):
		# Simulate command sequence: export for each file, then quit
		if self._cmd_index < len(self.files):
			filename, data = self.files[self._cmd_index]
			self._current_file = (filename, data)
			self._cmd_index += 1
			self._reading_filename = True
			self._reading_data = False
			self._current_data = data[:len(data) - self.short_by]
			self._current_data_offset = 0
			self._current_data_sent = 0
			self._send_data_header_calls = 0
			size = len(data) if self.report_size else 0
			return [CMD_EXPORT, len(filename.encode("utf-8")), size & 0xFFFFFFFF, size >> 32]
		else:
			return [CMD_QUIT, 0, 0, 0]

	def read(self, size):
		# Simulate reading file name or data
		if self._reading_filename:
			filename = self._current_file[0].encode("utf-8")
			self._reading_filename = False
			self._reading_data = True
			return filename[:size]
		elif self._reading_data:
			# Return file data for export
			data = self._current_data[self._current_data_sent:self._current_data_sent+size]
			self._current_data_sent += len(data)
			return data
		else:
			return b""

	def get_send_data_header(self):
		# Simulate sending data in one chunk, then finish
		if self._send_data_header_calls == 0:
			self._send_data_header_calls += 1
			data = self._current_data
			crc = crc32c.crc32c(data)
			return [0, len(data), crc]
		else:
			return [0, 0, 0]  # End of transfer

	def send_result(self, result, arg3=0, arg4=0):
		self.results.append(result)
		self.result_packets.append((result, arg3, arg4))

# test case for usb_export.py
class TestUsbExport(unittest.TestCase):
	def setUp(self):
		self.root = "test_output"
		os.makedirs(self.root, exist_ok=True)
		# 100 files named test1.bin, test2.bin, ..., test10.bin, each with different sizes
		self.files = [
			(f"test{i+1}.bin", bytes([65 + i]) * (i * 100 + 1)) for i in range(100)
		]
		self.fake_usb = FakeUsb(files=self.files)

	def tearDown(self):
		# Clean up created files/folders
		for f in os.listdir(self.root):
			os.remove(os.path.join(self.root, f))
		os.rmdir(self.root)

	def test_export_multiple_files(self):
		from usb_export import get_file_name, create_file_folder, wait_for_input

		# Simulate the main loop for all files
		for filename, data in self.files:
			cmd, name_len, _, _ = self.fake_usb.get_send_header_ex()
			self.assertEqual(cmd, CMD_EXPORT)

			file_name = get_file_name(self.fake_usb, name_len)
			self.assertEqual(file_name, filename)

			full_path = create_file_folder(self.root, file_name)
			self.fake_usb.send_result(RESULT_OK)

			self.assertTrue(wait_for_input(self.fake_usb, full_path))

			# Check file was created and contents match
			with open(full_path, "rb") as f:
				filedata = f.read()
			self.assertEqual(filedata, data)

		# After all files, should get CMD_QUIT
		cmd, _, _, _ = self.fake_usb.get_send_header_ex()
		self.assertEqual(cmd, CMD_QUIT)
		self.assertIn(RESULT_OK, self.fake_usb.results)

class TestTitleKey(unittest.TestCase):
	def test_parse(self):
		from usb_export import parse_title_key

		self.assertEqual(parse_title_key("Balatro 1.0.6 [0100CD801CE5E800][v393216][UPD].nsp"), ("0100CD801CE5E800", 393216))
		self.assertEqual(parse_title_key("Game [0100000000010000][v0][BASE].nsp"), ("0100000000010000", 0))
		# a folder in front of the name, and a lower case title id.
		self.assertEqual(parse_title_key("Game/Game [0100abcdef012000][v7].nsp"), ("0100ABCDEF012000", 7))

	def test_parse_no_key(self):
		from usb_export import parse_title_key

		self.assertIsNone(parse_title_key("testfile.bin"))
		self.assertIsNone(parse_title_key("Game [0100][v0].nsp"))
		self.assertIsNone(parse_title_key("Game [0100000000010000].nsp"))

class TestLibrary(unittest.TestCase):
	def test_has(self):
		from usb_export import Library

		lib = Library()
		self.assertTrue(lib.add("A [0100000000000001][v65536][UPD].nsp"))
		self.assertFalse(lib.add("not a title.txt"))

		# same version, and a newer version in the library, are both enough.
		self.assertTrue(lib.has("A [0100000000000001][v65536][UPD].nsp"))
		self.assertTrue(lib.has("A 1.0.0 [0100000000000001][v0][UPD].nsp"))
		# an older version in the library is not.
		self.assertFalse(lib.has("A [0100000000000001][v131072][UPD].nsp"))
		# other titles and names without a title id are never skipped.
		self.assertFalse(lib.has("B [0100000000000002][v0][BASE].nsp"))
		self.assertFalse(lib.has("testfile.bin"))

	def test_only_titles_count(self):
		from usb_export import Library

		# an nca or a part of a game card dump is named after its title, but isn't it.
		lib = Library()
		self.assertFalse(lib.add("A [0100000000000001][v0][BASE]/00112233445566778899aabbccddeeff.nca"))
		self.assertTrue(lib.add("A [0100000000000001][v0][BASE].nsp"))
		self.assertFalse(lib.has("A [0100000000000001][v0][BASE]/00112233445566778899aabbccddeeff.nca"))
		self.assertFalse(lib.has("A [0100000000000001][v0] (Initial Data).bin"))
		self.assertTrue(lib.has("A [0100000000000001][v0][BASE].nsz"))

	def test_add_keeps_highest_version(self):
		from usb_export import Library

		lib = Library()
		lib.add("A [0100000000000001][v131072][UPD].nsp")
		lib.add("A [0100000000000001][v65536][UPD].nsp")
		self.assertTrue(lib.has("A [0100000000000001][v131072][UPD].nsp"))

	def test_scan(self):
		from usb_export import Library

		with tempfile.TemporaryDirectory() as folder:
			os.makedirs(os.path.join(folder, "sub"))
			for name in [
				"A [0100000000000001][v0][BASE].nsp",
				os.path.join("sub", "B [0100000000000002][v65536][UPD].NSZ"),
				# unfinished transfers and other files must not count.
				"C [0100000000000003][v0][BASE].nsp.temp",
				"D [0100000000000004][v0][BASE].txt",
			]:
				open(os.path.join(folder, name), "wb").close()

			lib = Library()
			self.assertEqual(lib.scan(folder), 2)
			self.assertEqual(len(lib), 2)
			self.assertTrue(lib.has("A [0100000000000001][v0][BASE].nsp"))
			self.assertTrue(lib.has("B [0100000000000002][v65536][UPD].nsp"))
			self.assertFalse(lib.has("C [0100000000000003][v0][BASE].nsp"))
			self.assertFalse(lib.has("D [0100000000000004][v0][BASE].nsp"))

class TestUsbExportSkip(unittest.TestCase):
	FILES = [
		("A [0100000000000001][v0][BASE].nsp", b"a" * 1000),
		("B [0100000000000002][v65536][UPD].nsp", b"b" * 2000),
		("C [0100000000000003][v0][DLC].nsp", b"c" * 3000),
	]

	def test_skips_titles_in_library(self):
		from usb_export import run, Library

		lib = Library()
		lib.add("B 1.0.0 [0100000000000002][v65536][UPD].nsp")

		with tempfile.TemporaryDirectory() as root:
			usb = FakeUsb(files=self.FILES)
			self.assertEqual(run(usb, root, lib), (2, 1))

			self.assertTrue(os.path.exists(os.path.join(root, self.FILES[0][0])))
			self.assertFalse(os.path.exists(os.path.join(root, self.FILES[1][0])))
			self.assertTrue(os.path.exists(os.path.join(root, self.FILES[2][0])))

			# only the file in the library was answered with the skip flag.
			skips = [p for p in usb.result_packets if p[1] & RESULT_FLAG_SKIP]
			self.assertEqual(skips, [(RESULT_OK, RESULT_FLAG_SKIP, 0)])

			# nothing is left behind as a temp file.
			self.assertFalse([f for f in os.listdir(root) if f.endswith(".temp")])

	def test_without_library_receives_everything(self):
		from usb_export import run

		with tempfile.TemporaryDirectory() as root:
			usb = FakeUsb(files=self.FILES)
			self.assertEqual(run(usb, root), (3, 0))
			self.assertFalse([p for p in usb.result_packets if p[1] & RESULT_FLAG_SKIP])

			for name, data in self.FILES:
				with open(os.path.join(root, name), "rb") as f:
					self.assertEqual(f.read(), data)

	def test_same_title_twice_in_one_run(self):
		from usb_export import run, Library

		files = [
			("A [0100000000000001][v0][BASE].nsp", b"first"),
			("A copy [0100000000000001][v0][BASE].nsp", b"second"),
		]

		with tempfile.TemporaryDirectory() as root:
			self.assertEqual(run(FakeUsb(files=files), root, Library()), (1, 1))

	def test_incomplete_transfer_is_not_kept(self):
		from usb_export import run, Library

		lib = Library()
		name, data = self.FILES[0]

		with tempfile.TemporaryDirectory() as root:
			usb = FakeUsb(files=[(name, data)], short_by=10)
			self.assertEqual(run(usb, root, lib), (0, 0))

			# not moved into place, and not counted as something we have.
			self.assertFalse(os.path.exists(os.path.join(root, name)))
			self.assertTrue(os.path.exists(os.path.join(root, name + ".temp")))
			self.assertFalse(lib.has(name))

	def test_unknown_size_is_accepted(self):
		from usb_export import run

		# older switch builds and nsz exports don't send the size.
		name, data = self.FILES[0]

		with tempfile.TemporaryDirectory() as root:
			usb = FakeUsb(files=[(name, data)], report_size=False, short_by=10)
			self.assertEqual(run(usb, root), (1, 0))
			self.assertTrue(os.path.exists(os.path.join(root, name)))

if __name__ == "__main__":
	unittest.main()
