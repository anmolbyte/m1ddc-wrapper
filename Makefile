# -- VARIABLES

# Project name
NAME =		m1ddc
LIB = 		lib$(NAME)

# Compiler
CC =		clang
MIN_MACOS =	-mmacosx-version-min=12.0
CFLAGS =	-Wall -Werror -Wextra -fmodules $(MIN_MACOS)
CPPFLAGS =	-I $(INC_DIR)
DEPFLAGS =	-MMD

# Libraries
LDLIBS =	-framework CoreDisplay $(MIN_MACOS)

# Commands
RM =		rm -f
RMDIR =		rm -rf
MKDIR =		mkdir -p
MAKE =		make -C
AR =		ar -rcs

# Paths
INC_DIR =	headers
SRC_DIR =	sources
LIB_DIR =	library
BIN_DIR =	/usr/local/bin

# The public header is assembled in this order. i2c and avservice use types from ioregistry.
SOURCES =	ioregistry \
			i2c \
			avservice \
			m1ddc \

OBJ_DIR =	.objects
OBJECTS = 	$(patsubst %,$(OBJ_DIR)/%,$(SOURCES:=.o))

# Sources & Objects - Library
LIB_SRCS = 	$(filter-out m1ddc, $(SOURCES))
LIB_OBJS = 	$(patsubst %,$(OBJ_DIR)/%,$(LIB_SRCS:=.o))
LIB_HDRS = 	$(patsubst %,$(INC_DIR)/%,$(LIB_SRCS:=.h))

# -- IMPLICIT RULES / LINKING

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.m Makefile
	@$(CC) -c $< -o $@ $(CPPFLAGS) $(CFLAGS) $(DEPFLAGS)

$(OBJ_DIR):
	@$(MKDIR) $(OBJ_DIR)

$(LIB_DIR):
	@$(MKDIR) $(LIB_DIR)

$(NAME): $(OBJ_DIR) $(OBJECTS)
	@$(CC) $(LDLIBS) $(OBJECTS) -o $@
	@printf "Created binary \"$(NAME)\"\n"

$(LIB).a: $(LIB_DIR) $(OBJ_DIR) $(LIB_OBJS)
	@$(AR) $(LIB_DIR)/$@ $(LIB_OBJS)
	@printf "Created library \"$(LIB_DIR)/$@\"\n"

# For each header file, we do the following, using regular expressions:
# - Ignore the #ifndef _FILE/# define _FILE/#endif directives that begin/end the file
# - Extract the #import directives
# - Extract all the remaining # directives
# - Extract the rest: types and functions declarations.
# All the extracted lines are then appendend to the final header file.
$(LIB).h: $(LIB_DIR) $(LIB_HDRS)
	@imports=""; \
	directives=""; \
	declarations=""; \
	for file in $(LIB_HDRS); do \
		declarations="$$declarations\n\n/*\n * -- $$(basename $$file .h | tr '[:lower:]' '[:upper:]')\n*/\n"; \
		fileguard=$$(echo "_$$(basename $$file .h | tr '[:lower:]' '[:upper:]')_H"); \
		if [ "$$(head -n 1 $$file)" = "#ifndef $$fileguard" ]; then \
			filecontent=$$(sed -e '1,2d' -e '$$d' $$file); \
		else \
			filecontent=$$(cat $$file); \
		fi; \
		imports="$$imports\n$$(echo "$$filecontent" | grep -E "^#\s*import" | sort | uniq)"; \
		directives="$$directives\n$$(echo "$$filecontent" | grep -E "^#" | grep -vE "^#\s*import" | grep -vE "^#\s*include\s*\".*.h\"$$" )"; \
		declarations="$$declarations\n$$(echo "$$filecontent" | grep -vE "^#" )"; \
	done; \
	guard=$$(echo "_$(LIB)_H" | tr '[:lower:]' '[:upper:]'); \
	printf "#ifndef $$guard\n# define $$guard\n\n" > $(LIB_DIR)/$@; \
	printf "$$directives\n\n" >> $(LIB_DIR)/$@; \
	printf "$$imports\n\n" >> $(LIB_DIR)/$@; \
	printf "$$declarations\n\n" >> $(LIB_DIR)/$@; \
	printf "#endif" >> $(LIB_DIR)/$@; \
	sed -i '' -e '/^$$/N;/^\n$$/D' $(LIB_DIR)/$@; \

	@printf "Created header \"$(LIB_DIR)/$@\"\n"

# GUI App Bundle
APP_NAME =		m1ddc-gui
APP_BUNDLE =	$(APP_NAME).app
APP_BIN =		$(APP_BUNDLE)/Contents/MacOS/$(APP_NAME)
APP_RES =		$(APP_BUNDLE)/Contents/Resources
APP_ICON =		$(APP_RES)/AppIcon.icns
APP_PLIST =		$(APP_BUNDLE)/Contents/Info.plist
TEST_BIN =		test_m1ddc_gui
GUI_CFLAGS =	-std=c11 -O2 -Wall -Wextra -Werror $(MIN_MACOS) -I $(LIB_DIR)
APP_CFLAGS =	$(GUI_CFLAGS) -DNDEBUG
GUI_LDLIBS =	-framework AppKit -framework Foundation -framework CoreGraphics -framework CoreDisplay -framework IOKit -framework Carbon -lobjc

$(APP_BIN): $(SRC_DIR)/m1ddc_gui.c $(LIB).a $(LIB).h $(SRC_DIR)/AppIcon.icns Makefile
	@$(MKDIR) $(APP_BUNDLE)/Contents/MacOS $(APP_RES)
	@cp $(SRC_DIR)/AppIcon.icns $(APP_ICON)
	@$(CC) $(APP_CFLAGS) $< $(LIB_DIR)/$(LIB).a $(GUI_LDLIBS) -o $@
	@printf '<?xml version="1.0" encoding="UTF-8"?>\n\
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n\
<plist version="1.0">\n\
<dict>\n\
	<key>CFBundleDevelopmentRegion</key>\n\
	<string>en</string>\n\
	<key>CFBundleDisplayName</key>\n\
	<string>m1ddc Wrapper</string>\n\
	<key>CFBundleExecutable</key>\n\
	<string>$(APP_NAME)</string>\n\
	<key>CFBundleIconFile</key>\n\
	<string>AppIcon</string>\n\
	<key>CFBundleIdentifier</key>\n\
	<string>com.anmolbyte.m1ddc-wrapper</string>\n\
	<key>CFBundleInfoDictionaryVersion</key>\n\
	<string>6.0</string>\n\
	<key>CFBundleName</key>\n\
	<string>$(APP_NAME)</string>\n\
	<key>CFBundlePackageType</key>\n\
	<string>APPL</string>\n\
	<key>CFBundleShortVersionString</key>\n\
	<string>1.0.0</string>\n\
	<key>CFBundleVersion</key>\n\
	<string>1</string>\n\
	<key>LSMinimumSystemVersion</key>\n\
	<string>12.0</string>\n\
	<key>LSUIElement</key>\n\
	<true/>\n\
	<key>NSHighResolutionCapable</key>\n\
	<true/>\n\
</dict>\n\
</plist>\n' > $(APP_PLIST)
	@codesign --force --sign - $(APP_BUNDLE) 2>/dev/null || true
	@touch $(APP_BUNDLE)
	@printf "Created app bundle \"$(APP_BUNDLE)\"\n"

# -- RULES

.DEFAULT_GOAL := all

all: binary lib gui

binary: $(NAME)

lib: $(LIB).a $(LIB).h

gui: $(APP_BIN)

test: $(SRC_DIR)/m1ddc_gui.c $(LIB).a $(LIB).h
	@$(CC) $(GUI_CFLAGS) -DM1DDC_GUI_TEST -fsanitize=address,undefined -g $< $(LIB_DIR)/$(LIB).a -framework Foundation -framework CoreGraphics -framework CoreDisplay -framework IOKit -framework Carbon -lobjc -o $(TEST_BIN)
	@./$(TEST_BIN)
	@$(RM) $(TEST_BIN)
	@$(RMDIR) $(TEST_BIN).dSYM

clean:
	@if [ -e $(OBJ_DIR) ]; then \
		$(RMDIR) $(OBJ_DIR); \
		printf "Objects deleted\n"; \
	fi;

fclean: clean
	@if [ -e $(NAME) ]; then \
		$(RM) $(NAME); \
		printf "Binary deleted\n"; \
	fi;
	@if [ -e $(LIB_DIR) ]; then \
		$(RMDIR) $(LIB_DIR); \
		printf "Library deleted\n"; \
	fi;
	@if [ -e $(APP_BUNDLE) ]; then \
		$(RMDIR) $(APP_BUNDLE); \
		printf "App bundle deleted\n"; \
	fi;
	@if [ -e $(TEST_BIN) ]; then \
		$(RM) $(TEST_BIN); \
		printf "Test binary deleted\n"; \
	fi;
	@if [ -e $(TEST_BIN).dSYM ]; then \
		$(RMDIR) $(TEST_BIN).dSYM; \
	fi;

re: fclean all

install:
	/bin/mkdir -p $(BIN_DIR)
	sudo /usr/bin/install -s -m 0755 $(NAME) $(BIN_DIR)

.PHONY: all lib binary gui test clean fclean re install

-include $(OBJECTS:.o=.d)

