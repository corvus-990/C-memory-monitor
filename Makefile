COMPILE = gcc
FLAGS = -fPIC -shared -Wall 
LIBS = -ldl -pthread

mm: src/memory_monitor.c
	$(COMPILE) $(FLAGS) $< $(LIBS) -o mm.so