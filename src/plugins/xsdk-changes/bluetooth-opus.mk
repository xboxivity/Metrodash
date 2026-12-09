# The CELT encoder of libopus 1.5.2 (plugins/bluetooth/opus, its licence in COPYING), in fixed point, for the DualSense's sound.
OPUS_DIR := plugins/bluetooth/opus
OPUS_NAMES := bands celt celt_encoder celt_lpc cwrs entcode entdec entenc kiss_fft laplace mathops mdct modes pitch quant_bands rate vq
OPUS_OBJECTS := $(OPUS_NAMES:%=$(BUILD)/plugin/opus/%.o)
OPUS_FLAGS := -DOPUS_BUILD -DFIXED_POINT=1 -DDISABLE_FLOAT_API -DVAR_ARRAYS -I$(OPUS_DIR)/include -I$(OPUS_DIR)/celt -I$(OPUS_DIR)

$(BUILD)/plugin/opus/%.o: $(OPUS_DIR)/celt/%.c
	@mkdir -p $(@D)
	$(CC) $(PLUGIN_CFLAGS) -w $(OPUS_FLAGS) -c $< -o $@

$(BUILD)/plugin/bt_opus.o: plugins/bluetooth/bt_opus.c plugins/bluetooth/bt_opus.h
	@mkdir -p $(@D)
	$(CC) $(PLUGIN_CFLAGS) -w $(OPUS_FLAGS) -c $< -o $@

BLUETOOTH_MODULE_OBJECTS := $(BUILD)/plugin/bluetooth_module.o $(BUILD)/plugin/bt_opus.o $(OPUS_OBJECTS)
