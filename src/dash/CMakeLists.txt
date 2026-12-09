cmake_minimum_required(VERSION 3.25)
project(dash C)

# The launcher: a small title of its own that the dashboard carries inside it (stub_data.c) and starts to launch a game.
add_executable(stub stub.c logging.c)
set_target_properties(stub PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(stub PRIVATE -Os -mno-altivec -fno-tree-vectorize -Wall -Wextra -Werror)
xsdk_add_xex(stub NAME "Metrodash")
set_source_files_properties(stub_data.c PROPERTIES
	COMPILE_DEFINITIONS "STUB_XEX_PATH=\"${CMAKE_CURRENT_BINARY_DIR}/stub.xex\""
	OBJECT_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/stub")

add_executable(dash main.c ftp.c sfx.c font.c icons_data.c stb_impl.c iso2god.c discdlc.c zipiso.c fsx.c torrent.c tweb.c fileops.c qr.c
	zlib/adler32.c zlib/crc32.c zlib/inflate.c zlib/inftrees.c zlib/inffast.c zlib/zutil.c
	video.c player.c subs.c stub_data.c logging.c)
add_dependencies(dash stub)
set_target_properties(dash PROPERTIES C_STANDARD 17 C_EXTENSIONS ON)
target_compile_options(dash PRIVATE -Wall -Wextra -Werror -Wno-unused-const-variable)
# The video player: FFmpeg, built for the console (videotest/build_ffmpeg.sh), and the player on top of it.
if(NOT DEFINED FFMPEG)
	set(FFMPEG /root/ffmpeg-x360)
endif()
target_include_directories(dash PRIVATE ${FFMPEG}/include)
# No vector instructions of the compiler's own choosing: the console lacks some it would use.
set_source_files_properties(video.c player.c subs.c PROPERTIES COMPILE_OPTIONS "-O2;-mno-altivec;-fno-tree-vectorize")
# New threads are spread over the console's hardware threads while a video is open (video.c).
target_link_options(dash PRIVATE -Wl,--wrap=pthread_create)
# The log can be switched off (logging.c), in the dashboard and in the launcher.
foreach(program dash stub)
	target_link_options(${program} PRIVATE
		-Wl,--wrap=xsdk_log_open,--wrap=xsdk_log_write,--wrap=xsdk_log_write_bytes,--wrap=xsdk_log_close)
endforeach()
target_link_libraries(dash ${FFMPEG}/lib/libavformat.a ${FFMPEG}/lib/libavcodec.a ${FFMPEG}/lib/libswresample.a
	${FFMPEG}/lib/libavutil.a)
# stb_image and stb_truetype are third-party code; they build without -Werror.
set_source_files_properties(stb_impl.c PROPERTIES COMPILE_OPTIONS "-Wno-error;-w")
# So is zlib (1.3.1, the part that unpacks).
set_source_files_properties(zlib/adler32.c zlib/crc32.c zlib/inflate.c zlib/inftrees.c zlib/inffast.c zlib/zutil.c
	PROPERTIES COMPILE_OPTIONS "-Wno-error;-w")
xsdk_add_shaders(dash quad.vert quad.frag font.vert font.frag screen.vert yuv.frag)
xsdk_add_xex(dash NAME "Metrodash")
