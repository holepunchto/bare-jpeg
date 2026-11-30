#include <assert.h>
#include <bare/module.h>
#include <jpeglib.h>
#include <js.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

#define BARE_JPEG_MAX_PIXELS (1ull << 28)

static inline size_t
bare_jpeg__typedarray_element_size(js_typedarray_type_t type) {
  switch (type) {
  case js_int8array:
  case js_uint8array:
  case js_uint8clampedarray:
    return 1;
  case js_int16array:
  case js_uint16array:
  case js_float16array:
    return 2;
  case js_int32array:
  case js_uint32array:
  case js_float32array:
    return 4;
  case js_float64array:
  case js_bigint64array:
  case js_biguint64array:
    return 8;
  }

  return 0;
}

typedef struct {
  struct jpeg_error_mgr handle;
  jmp_buf jump;
  char message[JMSG_LENGTH_MAX];
} bare_jpeg_error_t;

static void
bare_jpeg__on_error_exit(j_common_ptr info) {
  bare_jpeg_error_t *error = (bare_jpeg_error_t *) info->err;

  info->err->format_message(info, error->message);

  longjmp(error->jump, 1);
}

static void
bare_jpeg__on_emit_message(j_common_ptr info, int level) {}

static void
bare_jpeg__on_finalize(js_env_t *env, void *data, void *finalize_hint) {
  free(data);
}

static js_value_t *
bare_jpeg_decode(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  uint8_t *jpeg;
  size_t len;
  err = js_get_typedarray_info(env, argv[0], NULL, (void **) &jpeg, &len, NULL, NULL);
  assert(err == 0);

  bare_jpeg_error_t error;

  struct jpeg_decompress_struct decoder;

  decoder.err = jpeg_std_error(&error.handle);

  jpeg_create_decompress(&decoder);

  error.handle.error_exit = bare_jpeg__on_error_exit;
  error.handle.emit_message = bare_jpeg__on_emit_message;

  if (setjmp(error.jump)) {
  err:
    err = js_throw_error(env, NULL, error.message);
    assert(err == 0);

    jpeg_destroy_decompress(&decoder);

    return NULL;
  }

  jpeg_mem_src(&decoder, jpeg, len);

  if (jpeg_read_header(&decoder, true) != JPEG_HEADER_OK) goto err;

  if (decoder.out_color_space == JCS_GRAYSCALE) decoder.out_color_space = JCS_RGB;

  jpeg_calc_output_dimensions(&decoder);

  JDIMENSION width = decoder.output_width;
  JDIMENSION height = decoder.output_height;
  JDIMENSION channels = decoder.output_components;

  if (channels < 3) {
    jpeg_destroy_decompress(&decoder);

    err = js_throw_error(env, NULL, "Unsupported JPEG color space");
    assert(err == 0);

    return NULL;
  }

  if ((uint64_t) width * height > BARE_JPEG_MAX_PIXELS) {
    jpeg_destroy_decompress(&decoder);

    err = js_throw_error(env, NULL, "JPEG dimensions exceed maximum");
    assert(err == 0);

    return NULL;
  }

  jpeg_start_decompress(&decoder);

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

#define V(n) \
  { \
    js_value_t *val; \
    err = js_create_int64(env, n, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, result, #n, val); \
    assert(err == 0); \
  }

  V(width);
  V(height);
#undef V

  len = (size_t) width * height * 4;

  js_value_t *buffer;

  uint8_t *data;
  err = js_create_unsafe_arraybuffer(env, len, (void **) &data, &buffer);

  if (err < 0) {
    jpeg_destroy_decompress(&decoder);

    return NULL;
  }

  err = js_set_named_property(env, result, "data", buffer);
  assert(err == 0);

  JSAMPARRAY scanlines = (*decoder.mem->alloc_sarray)((j_common_ptr) &decoder, JPOOL_IMAGE, width * channels, 1);

  JDIMENSION row = 0;

  while (decoder.output_scanline < decoder.output_height) {
    jpeg_read_scanlines(&decoder, scanlines, 1);

    const uint8_t *src = scanlines[0];
    uint8_t *dst = data + (size_t) row * width * 4;

    for (JDIMENSION x = 0; x < width; x++) {
      dst[x * 4 + 0] = src[x * channels + 0];
      dst[x * 4 + 1] = src[x * channels + 1];
      dst[x * 4 + 2] = src[x * channels + 2];
      dst[x * 4 + 3] = 255;
    }

    row++;
  }

  jpeg_finish_decompress(&decoder);
  jpeg_destroy_decompress(&decoder);

  return result;
}

static js_value_t *
bare_jpeg_encode(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 4;
  js_value_t *argv[4];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 4);

  js_typedarray_type_t type;
  uint8_t *data;
  size_t data_len;
  err = js_get_typedarray_info(env, argv[0], &type, (void **) &data, &data_len, NULL, NULL);
  assert(err == 0);

  data_len *= bare_jpeg__typedarray_element_size(type);

  int64_t width;
  err = js_get_value_int64(env, argv[1], &width);
  assert(err == 0);

  int64_t height;
  err = js_get_value_int64(env, argv[2], &height);
  assert(err == 0);

  int64_t quality;
  err = js_get_value_int64(env, argv[3], &quality);
  assert(err == 0);

  if (width < 0 || width > JPEG_MAX_DIMENSION || height < 0 || height > JPEG_MAX_DIMENSION) {
    err = js_throw_error(env, NULL, "Invalid JPEG dimensions");
    assert(err == 0);

    return NULL;
  }

  if ((uint64_t) width * height * 4 > data_len) {
    err = js_throw_error(env, NULL, "RGBA data is too short for the JPEG dimensions");
    assert(err == 0);

    return NULL;
  }

  bare_jpeg_error_t error;

  struct jpeg_compress_struct encoder;

  encoder.err = jpeg_std_error(&error.handle);

  jpeg_create_compress(&encoder);

  uint8_t *jpeg = NULL;
  unsigned long len = 0;
  uint8_t *dst = NULL;
  jpeg_mem_dest(&encoder, &jpeg, &len);

  encoder.image_width = width;
  encoder.image_height = height;
  encoder.input_components = 3;
  encoder.in_color_space = JCS_RGB;

  jpeg_set_defaults(&encoder);
  jpeg_set_quality(&encoder, quality, true);

  error.handle.error_exit = bare_jpeg__on_error_exit;
  error.handle.emit_message = bare_jpeg__on_emit_message;

  if (setjmp(error.jump)) {
  err:
    err = js_throw_error(env, NULL, error.message);
    assert(err == 0);

    free(jpeg);
    free(dst);

    jpeg_destroy_compress(&encoder);

    return NULL;
  }

  jpeg_start_compress(&encoder, true);

  dst = malloc((size_t) width * 3);

  while (encoder.next_scanline < encoder.image_height) {
    const uint8_t *src = data + (size_t) encoder.next_scanline * width * 4;

    for (JDIMENSION x = 0; x < (JDIMENSION) width; x++) {
      dst[x * 3 + 0] = src[x * 4 + 0];
      dst[x * 3 + 1] = src[x * 4 + 1];
      dst[x * 3 + 2] = src[x * 4 + 2];
    }

    jpeg_write_scanlines(&encoder, &dst, 1);
  }

  free(dst);

  jpeg_finish_compress(&encoder);
  jpeg_destroy_compress(&encoder);

  js_value_t *result;
  err = js_create_external_arraybuffer(env, jpeg, len, bare_jpeg__on_finalize, NULL, &result);
  assert(err == 0);

  return result;
}

static js_value_t *
bare_jpeg_read_header(js_env_t *env, js_callback_info_t *info) {
  int err;

  size_t argc = 1;
  js_value_t *argv[1];

  err = js_get_callback_info(env, info, &argc, argv, NULL, NULL);
  assert(err == 0);

  assert(argc == 1);

  uint8_t *jpeg;
  size_t len;
  err = js_get_typedarray_info(env, argv[0], NULL, (void **) &jpeg, &len, NULL, NULL);
  assert(err == 0);

  bare_jpeg_error_t error;
  struct jpeg_decompress_struct cinfo;

  cinfo.err = jpeg_std_error(&error.handle);

  jpeg_create_decompress(&cinfo);

  error.handle.error_exit = bare_jpeg__on_error_exit;
  error.handle.emit_message = bare_jpeg__on_emit_message;

  if (setjmp(error.jump)) {
  err:
    err = js_throw_error(env, NULL, error.message);
    assert(err == 0);

    jpeg_destroy_decompress(&cinfo);

    return NULL;
  }

  jpeg_mem_src(&cinfo, jpeg, len);

  for (int marker = 0; marker < 16; marker++) {
    jpeg_save_markers(&cinfo, JPEG_APP0 + marker, 0xffff);
  }

  jpeg_save_markers(&cinfo, JPEG_COM, 0xffff);

  if (jpeg_read_header(&cinfo, true) != JPEG_HEADER_OK) goto err;

  js_value_t *result;
  err = js_create_object(env, &result);
  assert(err == 0);

#define V_SET_INT(target, name, value) \
  { \
    js_value_t *val; \
    err = js_create_int64(env, value, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, target, name, val); \
    assert(err == 0); \
  }

#define V_SET_BOOL(target, name, value) \
  { \
    js_value_t *val; \
    err = js_get_boolean(env, value, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, target, name, val); \
    assert(err == 0); \
  }

  V_SET_INT(result, "width", cinfo.image_width);
  V_SET_INT(result, "height", cinfo.image_height);
  V_SET_INT(result, "components", cinfo.num_components);
  V_SET_INT(result, "precision", cinfo.data_precision);
  V_SET_INT(result, "colorSpace", cinfo.jpeg_color_space);
  V_SET_INT(result, "outputColorSpace", cinfo.out_color_space);
  V_SET_BOOL(result, "progressive", cinfo.progressive_mode);
  V_SET_BOOL(result, "arithmetic", cinfo.arith_code);
  V_SET_INT(result, "restartInterval", cinfo.restart_interval);
  V_SET_INT(result, "maxHSampFactor", cinfo.max_h_samp_factor);
  V_SET_INT(result, "maxVSampFactor", cinfo.max_v_samp_factor);
  V_SET_BOOL(result, "ccir601Sampling", cinfo.CCIR601_sampling);

  js_value_t *component_info;
  err = js_create_array_with_length(env, cinfo.num_components, &component_info);
  assert(err == 0);

  for (int c = 0; c < cinfo.num_components; c++) {
    jpeg_component_info *ci = &cinfo.comp_info[c];

    js_value_t *entry;
    err = js_create_object(env, &entry);
    assert(err == 0);

    V_SET_INT(entry, "id", ci->component_id);
    V_SET_INT(entry, "hSampFactor", ci->h_samp_factor);
    V_SET_INT(entry, "vSampFactor", ci->v_samp_factor);
    V_SET_INT(entry, "quantTblNo", ci->quant_tbl_no);

    err = js_set_element(env, component_info, c, entry);
    assert(err == 0);
  }

  err = js_set_named_property(env, result, "componentInfo", component_info);
  assert(err == 0);

  int quant_tables = 0;
  for (int i = 0; i < NUM_QUANT_TBLS; i++) {
    if (cinfo.quant_tbl_ptrs[i] != NULL) quant_tables++;
  }

  int dc_huff = 0, ac_huff = 0;
  for (int i = 0; i < NUM_HUFF_TBLS; i++) {
    if (cinfo.dc_huff_tbl_ptrs[i] != NULL) dc_huff++;
    if (cinfo.ac_huff_tbl_ptrs[i] != NULL) ac_huff++;
  }

  V_SET_INT(result, "quantTables", quant_tables);
  V_SET_INT(result, "dcHuffmanTables", dc_huff);
  V_SET_INT(result, "acHuffmanTables", ac_huff);

  if (cinfo.saw_JFIF_marker) {
    js_value_t *jfif;
    err = js_create_object(env, &jfif);
    assert(err == 0);

    V_SET_INT(jfif, "majorVersion", cinfo.JFIF_major_version);
    V_SET_INT(jfif, "minorVersion", cinfo.JFIF_minor_version);
    V_SET_INT(jfif, "densityUnit", cinfo.density_unit);
    V_SET_INT(jfif, "xDensity", cinfo.X_density);
    V_SET_INT(jfif, "yDensity", cinfo.Y_density);

    err = js_set_named_property(env, result, "jfif", jfif);
    assert(err == 0);
  } else {
    js_value_t *null_val;
    err = js_get_null(env, &null_val);
    assert(err == 0);
    err = js_set_named_property(env, result, "jfif", null_val);
    assert(err == 0);
  }

  if (cinfo.saw_Adobe_marker) {
    js_value_t *adobe;
    err = js_create_object(env, &adobe);
    assert(err == 0);

    V_SET_INT(adobe, "transform", cinfo.Adobe_transform);

    err = js_set_named_property(env, result, "adobe", adobe);
    assert(err == 0);
  } else {
    js_value_t *null_val;
    err = js_get_null(env, &null_val);
    assert(err == 0);
    err = js_set_named_property(env, result, "adobe", null_val);
    assert(err == 0);
  }

  uint32_t count = 0;
  for (jpeg_saved_marker_ptr m = cinfo.marker_list; m != NULL; m = m->next) {
    count++;
  }

  js_value_t *markers;
  err = js_create_array_with_length(env, count, &markers);
  assert(err == 0);

  uint32_t i = 0;
  for (jpeg_saved_marker_ptr m = cinfo.marker_list; m != NULL; m = m->next) {
    js_value_t *entry;
    err = js_create_object(env, &entry);
    assert(err == 0);

    V_SET_INT(entry, "marker", m->marker);

    uint8_t *data = malloc(m->data_length == 0 ? 1 : m->data_length);
    assert(data != NULL);

    memcpy(data, m->data, m->data_length);

    js_value_t *buffer;
    err = js_create_external_arraybuffer(env, data, m->data_length, bare_jpeg__on_finalize, NULL, &buffer);
    assert(err == 0);

    err = js_set_named_property(env, entry, "data", buffer);
    assert(err == 0);

    err = js_set_element(env, markers, i++, entry);
    assert(err == 0);
  }

  err = js_set_named_property(env, result, "markers", markers);
  assert(err == 0);

#undef V_SET_BOOL
#undef V_SET_INT

  jpeg_destroy_decompress(&cinfo);

  return result;
}

static js_value_t *
bare_jpeg_exports(js_env_t *env, js_value_t *exports) {
  int err;

#define V(name, fn) \
  { \
    js_value_t *val; \
    err = js_create_function(env, name, -1, fn, NULL, &val); \
    assert(err == 0); \
    err = js_set_named_property(env, exports, name, val); \
    assert(err == 0); \
  }

  V("decode", bare_jpeg_decode)
  V("encode", bare_jpeg_encode)
  V("readHeader", bare_jpeg_read_header)
#undef V

  return exports;
}

BARE_MODULE(bare_jpeg, bare_jpeg_exports)
