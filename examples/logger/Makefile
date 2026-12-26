#
#  The contents of this file are subject to the Initial
#  Developer's Public License Version 1.0 (the "License");
#  you may not use this file except in compliance with the
#  License. You may obtain a copy of the License at
#  http://www.ibphoenix.com/main.nfs?a=ibphoenix&page=ibp_idpl.
#
#  Software distributed under the License is distributed AS IS,
#  WITHOUT WARRANTY OF ANY KIND, either express or implied.
#  See the License for the specific language governing rights
#  and limitations under the License.
#
#  The Original Code was created by Adriano dos Santos Fernandes
#  for the Firebird Open Source RDBMS project.
#
#  Copyright (c) 2026 Adriano dos Santos Fernandes <adrianosf@gmail.com>
#  and all contributors signed below.
#
#  All Rights Reserved.
#  Contributor(s): ______________________________________.
#
#
#  Standalone Makefile for the fbSampleLogger example plugin.
#  It only uses the public Firebird interfaces from $(ROOT)/include
#  and is not linked with fbclient or any other Firebird library.
#
#  Usage:
#    make [ROOT=/path/to/installed/firebird]
#    make install [ROOT=/path/to/installed/firebird] [OUT=build-dir]
#
#  ROOT defaults to the source tree layout (../..), matching the
#  other examples. For an installed server, pass ROOT explicitly:
#    make ROOT=/opt/firebird
#    make install ROOT=/opt/firebird

ifndef ROOT
  ROOT=../..
endif

PLUGINS=$(ROOT)/plugins

LIB_PREFIX=lib
SHRLIB_EXT=so

ifndef INTERMED
  INTERMED=.
endif

ifdef OUT
  OUT_PLUG=$(OUT)/plugins
else
  OUT_PLUG=.
endif

LOGGER_NAME=$(LIB_PREFIX)fbSampleLogger.$(SHRLIB_EXT)
BLD_LOGGER=$(OUT_PLUG)/$(LOGGER_NAME)
LOGGER=$(PLUGINS)/$(LOGGER_NAME)

LOGGER_objects=$(INTERMED)/StdoutLogger.o

CXXFLAGS=-std=c++20 -pthread -I$(ROOT)/include -fPIC -Wall
LDFLAGS=-pthread -shared

$(INTERMED)/%.o: ./%.cpp
	$(CXX) $(CXXFLAGS) -c $(firstword $<) -o $@

.PHONY:		all plugin install clean

all:		plugin

plugin:		$(BLD_LOGGER)

$(BLD_LOGGER):	$(LOGGER_objects)
	$(CXX) $(LDFLAGS) $^ -o $@

clean:
	rm -f $(INTERMED)/*.o* $(BLD_LOGGER)

install:	$(LOGGER)

$(LOGGER):	$(BLD_LOGGER)
	cp $^ $@
