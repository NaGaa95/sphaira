import argparse
import crc32c
import re
import sys
import os
from pathlib import Path
from typing import Optional
from usb_common import *

# exports are named "Name [TitleID][vVersion][TYPE].nsp". the title id and
# version are all that is needed to know whether a title is already in the
# library, so there is no need to open the file or have prod.keys.
TITLE_KEY_RE = re.compile(r'\[([0-9A-Fa-f]{16})\]\s*\[v(\d+)\]')
LIBRARY_EXTENSIONS = ('.nsp', '.nsz')
TITLE_EXTENSIONS = LIBRARY_EXTENSIONS + ('.xci', '.xcz')

# an nca, or a part of a game card such as its certificate, is named after its
# title as well.
def is_title_file(name: str) -> bool:
    return name.lower().endswith(TITLE_EXTENSIONS)

def parse_title_key(name: str) -> Optional[tuple[str, int]]:
    match = TITLE_KEY_RE.search(name)
    if (match is None):
        return None

    return match.group(1).upper(), int(match.group(2))

class Library:
    def __init__(self):
        # title id -> highest version that we have.
        self.__versions: dict[str, int] = {}

    def __len__(self) -> int:
        return len(self.__versions)

    def add(self, name: str) -> bool:
        key = parse_title_key(name) if is_title_file(name) else None
        if (key is None):
            return False

        [title_id, version] = key
        if (version > self.__versions.get(title_id, -1)):
            self.__versions[title_id] = version
        return True

    def has(self, name: str) -> bool:
        key = parse_title_key(name) if is_title_file(name) else None
        if (key is None):
            return False

        # having a newer version of the same title is enough.
        [title_id, version] = key
        return self.__versions.get(title_id, -1) >= version

    # adds every nsp / nsz below the folder, returns how many files were used.
    def scan(self, folder: str) -> int:
        count = 0
        for dirpath, _, filenames in os.walk(folder):
            for name in filenames:
                # a ".temp" file is a transfer that never finished.
                if (name.lower().endswith(LIBRARY_EXTENSIONS) and self.add(name)):
                    count += 1
        return count

def get_file_name(usb: Usb, name_length: int) -> str:
    return bytes(usb.read(name_length)).decode('utf-8')

def create_file_folder(root: Path, file_path: Path) -> Path:
    # todo: check if it already exists.
    full_path = Path(root + "/" + file_path)
    full_path.parent.mkdir(exist_ok=True, parents=True)
    print("created folder")

    return full_path

# returns True if the file was received completely and moved into place.
# expected_size is the size the switch said it would send, 0 if it didn't say.
def wait_for_input(usb: Usb, path: Path, expected_size: int = 0) -> bool:
    print("now waiting for intput\n")

    # write to a temp file and only move it into place once the transfer is
    # known to be complete. this way a cancelled export is never mistaken for
    # a finished one, by the library scan or by the user.
    temp_path = str(path) + ".temp"

    with open(temp_path, "wb") as file:
        print("opened file {}".format(temp_path))

        while True:
            [off, size, crc32c_want] = usb.get_send_data_header()

            # todo: this isn't needed really.
            usb.send_result(RESULT_OK)

            # check if we should finish now.
            if (off == 0 and size == 0):
                break

            # read the buffer and calculate the crc32c.
            buf = usb.read(size)
            crc32c_got = crc32c.crc32c(buf)

            # validate the crc32c matches.
            if (crc32c_want != crc32c_got):
                usb.send_result(RESULT_ERROR)
                continue

            try:
                file.seek(off)
                file.write(buf)
                usb.send_result(RESULT_OK)
            except OSError as e:
                print("Error: failed to write: {} at: {} size: {} error: {}".format(e.filename, off, size, str(e)))
                usb.send_result(RESULT_ERROR)

    written = os.path.getsize(temp_path)
    if (expected_size != 0 and written != expected_size):
        print("Error: incomplete transfer of {}, got {} of {} bytes, keeping {}".format(path, written, expected_size, temp_path))
        return False

    os.replace(temp_path, path)
    return True

# handles commands until the switch quits. library can be None, which never skips.
def run(usb: Usb, root_path: str, library: Optional[Library] = None) -> tuple[int, int]:
    received = 0
    skipped = 0

    # wait for command.
    while True:
        [cmd, arg3, arg4, arg5] = usb.get_send_header_ex()

        if (cmd == CMD_QUIT):
            usb.send_result(RESULT_OK)
            break
        elif (cmd == CMD_EXPORT):
            usb.send_result(RESULT_OK)

            # todo: handle and return errors here.
            file_name = get_file_name(usb, arg3)

            # the size is zero if the switch doesn't know it (older versions, nsz).
            expected_size = (arg5 << 32) | arg4

            if (library is not None and library.has(file_name)):
                print("skipping {}, already in the library".format(file_name))
                usb.send_result(RESULT_OK, RESULT_FLAG_SKIP)
                skipped += 1
                continue

            full_path = create_file_folder(root_path, file_name)
            usb.send_result(RESULT_OK)

            if (wait_for_input(usb, full_path, expected_size)):
                received += 1

                # a later export of the same title in this run can now be skipped.
                if (library is not None):
                    library.add(file_name)
        else:
            usb.send_result(RESULT_ERROR)
            break

    return received, skipped

if __name__ == '__main__':
    print("hello world")

    parser = argparse.ArgumentParser(description="receives exports from sphaira over usb")
    parser.add_argument('folder', help="folder to write the exported files to")
    parser.add_argument('--library', action='append', default=[], metavar='DIR',
        help="folder with titles you already have, scanned recursively. exports whose "
             "title id and version (or a newer version) are already there, or already in "
             "the export folder, are skipped instead of sent. can be used more than once.")
    args = parser.parse_args()

    root_path = args.folder

    if (not os.path.isdir(root_path)):
        raise ValueError('must be a dir!')

    library = None
    if (args.library):
        library = Library()

        # what is already in the export folder counts as having it.
        files = 0
        for folder in args.library + [root_path]:
            if (not os.path.isdir(folder)):
                raise ValueError('library must be a dir: {}'.format(folder))
            files += library.scan(folder)

        print("library: {} titles in {} files".format(len(library), files))

    usb = Usb()

    try:
        # get usb endpoints.
        usb.wait_for_connect()

        [received, skipped] = run(usb, root_path, library)
        print("done, received {} skipped {}".format(received, skipped))

    except Exception as inst:
        print("An exception occurred " + str(inst))
