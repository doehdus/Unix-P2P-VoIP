CC = cc

CFLAGS = -Wall -Wextra -O2

PA_CFLAGS = $(shell pkg-config --cflags portaudio-2.0)
PA_LIBS = $(shell pkg-config --libs portaudio-2.0)

IPC_LIBS = -pthread

ifeq ($(shell uname -s),Linux)
IPC_LIBS += -lrt
endif

TARGET = voicechat

REC_OBJS = recording.o wav.o file_manager.o logger.o

IPC_OBJS = ring_buffer.o processing.o

OBJS = main.o capture.o playback.o ipc.o network.o \
       $(REC_OBJS) $(IPC_OBJS) ui.o


all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) -o $(TARGET) $(PA_LIBS) $(IPC_LIBS) -lm

main.o: main.c config.h capture.h playback.h ipc.h network.h \
        recording.h file_manager.h logger.h \
        ring_buffer.h processing.h ui.h
	$(CC) $(CFLAGS) -c main.c

capture.o: capture.c capture.h config.h
	$(CC) $(CFLAGS) $(PA_CFLAGS) -c capture.c

playback.o: playback.c playback.h config.h
	$(CC) $(CFLAGS) $(PA_CFLAGS) -c playback.c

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

ring_buffer.o: ring_buffer.c ring_buffer.h config.h
	$(CC) $(CFLAGS) -c ring_buffer.c

# [call-ui] experimental in-call terminal screen
ui.o: ui.c ui.h
	$(CC) $(CFLAGS) -c ui.c

processing.o: processing.c processing.h ring_buffer.h config.h
	$(CC) $(CFLAGS) -c processing.c


test_recording: test_recording.o $(REC_OBJS)
	$(CC) test_recording.o $(REC_OBJS) -o test_recording -lm

test_recording.o: test_recording.c recording.h wav.h file_manager.h logger.h config.h
	$(CC) $(CFLAGS) -c test_recording.c

test-recording: test_recording
	./test_recording


test_ipc: test_ipc.o $(IPC_OBJS)
	$(CC) test_ipc.o $(IPC_OBJS) -o test_ipc $(IPC_LIBS)

test_ipc.o: test_ipc.c ring_buffer.h processing.h config.h
	$(CC) $(CFLAGS) -c test_ipc.c

test-ipc: test_ipc
	./test_ipc


run: $(TARGET)
	./$(TARGET)

run-udp-local: $(TARGET)
	./$(TARGET) 127.0.0.1

clean:
	rm -f $(OBJS) $(TARGET) test_recording.o test_recording \
	      test_ipc.o test_ipc

.PHONY: all run run-udp-local test-recording test-ipc clean
