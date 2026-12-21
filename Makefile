COMPILE = gcc
FLAGS = -fPIC -shared -Wall 
LIBS = -ldl -pthread

mm: memory_monitor.c
	$(COMPILE) $(FLAGS) $< $(LIBS) -o mm.so