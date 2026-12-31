# The host renderer (see render.cpp): the firmware's UI and engines, built
# for the computer with stand-ins for the Pod's hardware (fake/).
SRC   = ../../../src
CXX  ?= clang++
# -MMD: each object also rebuilds when a header it includes changes.
# Checked for undefined behaviour as it runs (an index out of range, say):
# the audit walks every page, and a manual render runs real firmware too.
SAN   = -fsanitize=undefined -fsanitize=bounds
# Uninitialised memory zeroed: a struct's padding is then the same in every
# save, so the file audit's byte comparisons see only real differences.
FLAGS = -std=gnu++17 -O1 -g -fno-omit-frame-pointer -ftrivial-auto-var-init=zero $(SAN) -w -MMD -MP -D'section(x)=used' -include fake/stm32h7xx.h \
        -Ifake -I$(SRC) -I$(SRC)/libDaisy/src -I$(SRC)/DaisySP/Source \
        -I$(SRC)/DaisySP/DaisySP-LGPL/Source \
        $(addprefix -I,$(shell find $(SRC)/DaisySP/Source $(SRC)/DaisySP/DaisySP-LGPL/Source -type d))
FW    = ui ui_supersaw ui_lfo ui_midicc ui_graphics font_tomthumb performance_store looper_layer \
        tempo_clock granular_engine dexed_synth dexed_sysex dexed_factory_data \
        dattorro_reverb ensemble_synth ensemble_factory_data supersaw_synth sample_synth \
        sequencer arpeggiator gain_ramp output_stage string_bank envelope voice_guard note_queue
MSFA  = exp2 freqlut sin fm_op_kernel fm_core env pitchenv lfo porta dx7note EngineMsfa
DSP   = $(shell find $(SRC)/DaisySP/Source $(SRC)/DaisySP/DaisySP-LGPL/Source -name '*.cpp')
OBJ   = $(addprefix obj/fw_,$(addsuffix .o,$(FW))) $(addprefix obj/msfa_,$(addsuffix .o,$(MSFA))) \
        $(patsubst %.cpp,obj/dsp_%.o,$(notdir $(DSP))) obj/render.o obj/host_ff.o obj/host_usb.o obj/host_dir.o obj/oled_fonts.o

render: $(OBJ)
	$(CXX) $(SAN) -o $@ $(OBJ)

# The screen audit (audit.cpp): the same, with the Tom Thumb text calls
# renamed in their own object so audit.cpp can see each one.
AUDIT_OBJ = $(filter-out obj/render.o obj/fw_font_tomthumb.o,$(OBJ)) obj/audit.o obj/audit_font.o
audit: $(AUDIT_OBJ)
	$(CXX) $(SAN) -o $@ $(AUDIT_OBJ)
obj/audit.o: audit.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
obj/audit_font.o: $(SRC)/font_tomthumb.cpp | obj
	$(CXX) $(FLAGS) -DTomThumbDrawText=TomThumbDrawText_real -DTomThumbDrawChar=TomThumbDrawChar_real \
	    -DTomThumbDrawTextVertical=TomThumbDrawTextVertical_real -c $< -o $@

# The file audit (files.cpp): saving and loading checked against the card.
FILES_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/files.o
files: $(FILES_OBJ)
	$(CXX) $(SAN) -o $@ $(FILES_OBJ)
obj/files.o: files.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@

# Direct Record's buttons (capture.cpp), on Grains and SMPVO.
CAPTURE_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/capture.o
capture: $(CAPTURE_OBJ)
	$(CXX) $(SAN) -o $@ $(CAPTURE_OBJ)
obj/capture.o: capture.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@

# Global Speed's pitch in every engine (tape.cpp).
TAPE_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/tape.o
tape: $(TAPE_OBJ)
	$(CXX) $(SAN) -o $@ $(TAPE_OBJ)
obj/tape.o: tape.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@

# The tape reel (reel.cpp), with the audio callback's part out of main.cpp.
REEL_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/reel.o
reel: $(REEL_OBJ)
	$(CXX) $(SAN) -o $@ $(REEL_OBJ)
obj/reel_glue.inc: $(SRC)/main.cpp | obj
	sed -n '/^static TapeReel  g_reel;/,/^\/\/ The codec.s DMA/p' $< > $@
obj/reel.o: reel.cpp render.cpp obj/reel_glue.inc | obj
	$(CXX) $(FLAGS) -I. -c $< -o $@

# The MIDI audit (midi.cpp): libDaisy's MIDI parser against the spec.
midi: midi.cpp $(SRC)/libDaisy/src/hid/midi_parser.cpp
	$(CXX) -std=gnu++17 -O1 -g $(SAN) -w -I$(SRC)/libDaisy/src -o $@ midi.cpp $(SRC)/libDaisy/src/hid/midi_parser.cpp

# The editor protocol's audit (editorfuzz.cpp): editor.cpp sent random SysEx.
EDFUZZ_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/editorfuzz.o obj/fw_editor.o
editorfuzz: $(EDFUZZ_OBJ)
	$(CXX) $(SAN) -o $@ $(EDFUZZ_OBJ)
obj/editorfuzz.o: editorfuzz.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@

# The audio audit (audio.cpp): every engine rendered after random settings.
AUDIO_OBJ = $(filter-out obj/render.o,$(OBJ)) obj/audio.o obj/fw_editor.o
audio: $(AUDIO_OBJ)
	$(CXX) $(SAN) -o $@ $(AUDIO_OBJ)
obj/audio.o: audio.cpp render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@

obj/fw_%.o: $(SRC)/%.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
# msfa (the DX7 engine, upstream code) on purpose: shifts negative values
# left (a multiply), lets its fixed-point phases wrap (signed overflow), and
# past the top of Freqlut's table shifts by a negative count (an operator
# far above hearing goes to 0 on ARM). None of it reported.
obj/msfa_%.o: $(SRC)/msfa/%.cpp | obj
	$(CXX) $(FLAGS) -fno-sanitize=shift-base,shift-exponent,signed-integer-overflow -c $< -o $@
obj/render.o: render.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
obj/host_ff.o: host_ff.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
obj/host_usb.o: host_usb.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
obj/host_dir.o: host_dir.c | obj
	cc -O1 -c $< -o $@
obj/oled_fonts.o: $(SRC)/libDaisy/src/util/oled_fonts.c | obj
	cc -O1 -w -I$(SRC)/libDaisy/src -c $< -o $@
vpath %.cpp $(sort $(dir $(DSP)))
obj/dsp_%.o: %.cpp | obj
	$(CXX) $(FLAGS) -c $< -o $@
obj:
	mkdir -p obj

-include $(wildcard obj/*.d)
clean:
	rm -rf obj render audit files midi editorfuzz audio
