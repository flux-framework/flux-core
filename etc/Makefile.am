#if HAVE_SYSTEMD
systemdsystemunit_DATA = \
	flux.service \
	flux-housekeeping@.service \
	flux-prolog@.service \
	flux-epilog@.service
#endif

tmpfilesdir = $(prefix)/lib/tmpfiles.d
crondailydir = $(sysconfdir)/cron.daily
fluxrc1dir = $(fluxconfdir)/rc1.d
fluxbashcompletiondir = $(fluxdatadir)/bash-completion

tmpfiles_DATA = flux.conf

dist_crondaily_SCRIPTS = \
	cron.daily/50-flux-dump \
	cron.daily/51-flux-gc

nobase_dist_fluxlibexec_DATA = \
	modprobe/rc1.py \
	modprobe/rc3.py

nobase_dist_fluxdata_DATA = \
	modprobe/modprobe.toml

fluxlibexec_SCRIPTS = \
	flux-run-system-scripts

# Install empty modprobe/*.d directories after rc1.py and rc3.py are installed
# Install empty fluxlibexecdir/{prolog,epilog,housekeeping}.d directories
# Install empty fluxlibexecdir/cli/plugins directory
# Install empty fluxbashcompletiondir directory
install-data-hook:
	$(MKDIR_P) $(DESTDIR)$(fluxbashcompletiondir)
	for dir in $(fluxconfdir) $(fluxdatadir); do \
	  $(MKDIR_P) $(DESTDIR)$$dir/modprobe/modprobe.d; \
	done
	for dir in $(fluxconfdir) $(fluxlibexecdir); do \
	  $(MKDIR_P) $(DESTDIR)$$dir/modprobe/rc1.d; \
	  $(MKDIR_P) $(DESTDIR)$$dir/modprobe/rc3.d; \
	done
	for dir in prolog.d epilog.d housekeeping.d cli/plugins; do \
	  $(MKDIR_P) $(DESTDIR)$(fluxlibexecdir)/$$dir; \
	done

# Remove empty modprobe/{prolog,epilog,housekeeping}.d directories on uninstall
uninstall-hook:
	rmdir $(DESTDIR)$(fluxbashcompletiondir) 2>/dev/null || :
	for dir in $(fluxconfdir) $(fluxdatadir); do \
	  rmdir $(DESTDIR)$$dir/modprobe/modprobe.d 2>/dev/null || :; \
	done
	for dir in $(fluxconfdir) $(fluxlibexecdir); do \
	  rmdir $(DESTDIR)$$dir/modprobe/rc1.d 2>/dev/null || :; \
	  rmdir $(DESTDIR)$$dir/modprobe/rc3.d 2>/dev/null || :; \
	done
	for dir in $(fluxconfdir) $(fluxlibexecdir) $(fluxdatadir); do \
	  rmdir $(DESTDIR)$$dir/modprobe 2>/dev/null || :; \
	done
	for dir in prolog.d epilog.d housekeeping.d; do \
	  rmdir $(DESTDIR)$(fluxlibexecdir)/$$dir 2>/dev/null || :; \
	done

fluxhelpdir = $(datadir)/flux/help.d
fluxhelp_DATA = flux/help.d/core.json
flux/help.d/core.json: $(top_srcdir)/doc/manpages.py
	$(AM_V_GEN)umask 077 && $(MKDIR_P) flux/help.d && \
	$(PYTHON) $(srcdir)/gen-cmdhelp.py $< > $@

if !ENABLE_DOCS
fluxnodocsdir = $(datadir)/flux/.nodocs
fluxnodocs_DATA = flux/.nodocs
flux/.nodocs:
	$(AM_V_GEN)umask 077 && $(MKDIR_P) flux && \
	touch flux/.nodocs
endif

clean-local:
	-rm -rf flux

CLEANFILES = \
	completions/flux \
	completions/flux.tcsh \
	completions/flux.csh

if WITH_PKG_CONFIG
pkgconfig_DATA = flux-core.pc \
	flux-pmi.pc \
	flux-optparse.pc \
	flux-idset.pc \
	flux-schedutil.pc \
	flux-hostlist.pc \
	flux-resourcecount.pc \
	flux-taskmap.pc
endif

noinst_SCRIPTS = \
	completions/get_core_commands.sh \
	completions/flux.pre \
	completions/flux.tcsh.in \
	completions/flux.csh.in

EXTRA_DIST = \
	gen-cmdhelp.py \
	flux.conf \
	$(noinst_SCRIPTS)

completions/flux: completions/flux.pre completions/get_core_commands.sh \
		$(top_srcdir)/src/cmd/Makefile.am \
		$(top_srcdir)/src/broker/Makefile.am
	$(AM_V_GEN)$(MKDIR_P) completions && \
	$(SED) 's|@fluxbashcompletiondir@|$(fluxbashcompletiondir)|' $< > $@ && \
	$(srcdir)/completions/get_core_commands.sh \
	$(top_srcdir)/src/cmd/Makefile.am \
	$(top_srcdir)/src/broker/Makefile.am >> $@ && \
	echo '[[ $${BASH_SOURCE[0]} != "$$0" ]] || _flux_tcsh' >> $@

bashcomp_DATA =	completions/flux

# The tcsh completion runs the bash completion script
completions/flux.tcsh: completions/flux.tcsh.in
	$(AM_V_GEN)$(MKDIR_P) completions && \
	$(SED) -e 's|@fluxbashcompletion@|$(bashcompdir)/flux|' \
	    -e 's|@fluxtcshcompletion@|$(fluxcompletionsdir)/flux.tcsh|' \
	    $< > $@

fluxcompletionsdir = $(fluxdatadir)/completions
fluxcompletions_DATA = \
	completions/flux.tcsh \
	completions/flux.csh

# For packages to install in the system csh startup files
completions/flux.csh: completions/flux.csh.in
	$(AM_V_GEN)$(MKDIR_P) completions && \
	$(SED) 's|@fluxtcshcompletion@|$(fluxcompletionsdir)/flux.tcsh|g' \
	    $< > $@
