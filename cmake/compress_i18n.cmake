# cmake -DDIR=<romfs/i18n> -P compress_i18n.cmake
# the translations are most of the romfs, as zstd they take a quarter of it.
file(GLOB files "${DIR}/*.json")
foreach (file ${files})
    file(REMOVE "${file}.zst")
    file(ARCHIVE_CREATE OUTPUT "${file}.zst" PATHS "${file}" FORMAT raw COMPRESSION Zstd COMPRESSION_LEVEL 19)
    file(REMOVE "${file}")
endforeach()
