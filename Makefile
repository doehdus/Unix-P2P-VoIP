
CC = cc

CFLAGS = -Wall -Wextra -O2
PA_CFLAGS = $(shell pkg-config --cflags portaudio-2.0)
PA_LIBS = $(shell pkg-config --libs portaudio-2.0)

TARGET = voicechat

# Recording / file / log modules (no PortAudio needed)
REC_OBJS = recording.o wav.o file_manager.o logger.o

OBJS = main.o capture.o playback.o ipc.o network.o ui.o $(REC_OBJS)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $(TARGET) $(PA_LIBS) -lm

main.o: main.c config.h capture.h playback.h ipc.h network.h \
        recording.h file_manager.h logger.h ui.h
	$(CC) $(CFLAGS) -c main.c

capture.o: capture.c capture.h config.h
	$(CC) $(CFLAGS) $(PA_CFLAGS) -c capture.c

playback.o: playback.c playback.h config.h
	$(CC) $(CFLAGS) $(PA_CFLAGS) -c playback.c

# [call-ui] experimental in-call terminal screen
ui.o: ui.c ui.h
	$(CC) $(CFLAGS) -c ui.c

ipc.o: ipc.c ipc.h config.h
	$(CC) $(CFLAGS) -c ipc.c

network.o: network.c network.h config.h
	$(CC) $(CFLAGS) -c network.c

recording.o: recording.c recording.h wav.h logger.h config.h
	$(CC) $(CFLAGS) -c recording.c

wav.o: wav.c wav.h config.h
	$(CC) $(CFLAGS) -c wav.c

file_manager.o: file_manager.c file_manager.h wav.h logger.h config.h
	$(CC) $(CFLAGS) -c file_manager.c

logger.o: logger.c logger.h config.h
	$(CC) $(CFLAGS) -c logger.c

# Standalone test: sine waves -> tx/rx/mix WAV, session dirs, log, call list
test_recording: test_recording.o $(REC_OBJS)
	$(CC) test_recording.o $(REC_OBJS) -o test_recording -lm

test_recording.o: test_recording.c recording.h wav.h file_manager.h logger.h config.h
	$(CC) $(CFLAGS) -c test_recording.c

test-recording: test_recording
	./test_recording

run: $(TARGET)
	./$(TARGET)

# UDP call to yourself through 127.0.0.1 (no second machine needed)
run-udp-local: $(TARGET)
	./$(TARGET) 127.0.0.1

clean:
	rm -f $(OBJS) $(TARGET) $(REC_OBJS) test_recording.o test_recording

.PHONY: all run run-udp-local test-recording clean
