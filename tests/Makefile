INCLUDES = -I..
CFLAGS = -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -DSTB_DIVIDE_TEST
CPPFLAGS = -Wno-write-strings -DSTB_DIVIDE_TEST

# Uncomment this line for reproducing OSS-Fuzz bugs with image_fuzzer
#CFLAGS += -O -fsanitize=address 

all:
	$(CC) $(INCLUDES) $(CFLAGS) ../stb_vorbis.c test_c_compilation.c test_c_lexer.c test_dxt.c test_easyfont.c test_image.c test_image_write.c test_perlin.c test_sprintf.c test_truetype.c test_voxel.c -lm
	$(CC) $(INCLUDES) $(CPPFLAGS) -DDEFINE_MAIN -std=c++0x test_cpp_compilation.cpp -lm -lstdc++
	$(CC) $(INCLUDES) $(CFLAGS) -DIWT_TEST image_write_test.c -lm -o image_write_test
	$(CC) $(INCLUDES) $(CFLAGS) fuzz_main.c stbi_read_fuzzer.c -lm -o image_fuzzer

# HDR (Radiance RGBE) float decoding, exposure scaling order and edge-case
# coverage. These tests include the implementation with STB_IMAGE_STATIC and
# are built/run independently of the default 'all' target.
hdr_test: test_hdr_exposure test_hdr_conv_roundtrip
	./test_hdr_exposure
	./test_hdr_conv_roundtrip

test_hdr_exposure: test_hdr_exposure.c ../stb_image.h
	$(CC) $(INCLUDES) $(CFLAGS) -std=c99 -O2 -Wall -Wextra $< -lm -o $@

test_hdr_conv_roundtrip: test_hdr_conv_roundtrip.c ../stb_image.h ../stb_image_write.h
	$(CC) $(INCLUDES) $(CFLAGS) -std=c99 -O2 -Wall -Wextra $< -lm -o $@

.PHONY: hdr_test
