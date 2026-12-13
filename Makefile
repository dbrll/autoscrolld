NAME    = autoscrolld
LABEL   = dbrll.$(NAME)
BINDIR  = $(HOME)/.local/bin
PLIST   = $(HOME)/Library/LaunchAgents/$(LABEL).plist
DOMAIN  = gui/$(shell id -u)

# Uses a self-signed code signing certificate named "autoscrolld" if one exists
# in the keychain: the signature then stays stable across builds, so the
# Accessibility permission is kept. Otherwise, ad-hoc signature.
CERT    = autoscrolld
SIGN_ID = $(shell security find-identity -p codesigning | grep -q '"$(CERT)"' && echo $(CERT) || echo -)

CFLAGS  = -O2 -Wall -Wextra
LDLIBS  = -framework ApplicationServices -framework Carbon

$(NAME): $(NAME).c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)
	codesign -f -s $(SIGN_ID) --identifier $(LABEL) $@

install: $(NAME)
	-launchctl bootout $(DOMAIN)/$(LABEL) 2>/dev/null
	mkdir -p $(BINDIR) $(dir $(PLIST))
	install -m 755 $(NAME) $(BINDIR)/$(NAME)
	sed -e 's|@LABEL@|$(LABEL)|g' -e 's|@BIN@|$(BINDIR)/$(NAME)|g' $(NAME).plist.in > $(PLIST)
	launchctl bootstrap $(DOMAIN) $(PLIST)

uninstall:
	-launchctl bootout $(DOMAIN)/$(LABEL)
	rm -f $(PLIST) $(BINDIR)/$(NAME)

stop:
	-launchctl bootout $(DOMAIN)/$(LABEL)

restart:
	launchctl kickstart -k $(DOMAIN)/$(LABEL)

log:
	tail -f /tmp/$(NAME).log

clean:
	rm -f $(NAME)

.PHONY: install uninstall stop restart log clean
