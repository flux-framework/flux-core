#!/bin/bash
#
# Copyright 2020 Lawrence Livermore National Security, LLC
# (c.f. AUTHORS, NOTICE.LLNS, COPYING)
#
# This file is part of the Flux resource manager framework.
# For details, see https://github.com/flux-framework.
#
# SPDX-License-Identifier: LGPL-3.0
#

# List the names of the flux-core commands that are not builtins of the
# flux front end: the flux-* programs and scripts named in each
# Makefile.am given as an argument. Builtins are found at run time in the
# description of the front end.
get_core_commands() {
    local commands="" makefile line word inlist

    for makefile in "$@"; do
        inlist=0
        while read -r line; do
            case $line in
            *fluxcmd_PROGRAMS*=*|*fluxcmd_SCRIPTS*=*|BUILT_SOURCES*=*)
                inlist=1
                ;;
            esac
            ((inlist)) || continue
            for word in $line; do
                case $word in
                flux-*\$*)
                    ;;
                flux-*)
                    word="${word#flux-}"
                    commands+="${word%.py} "
                    ;;
                esac
            done
            [[ $line == *\\ ]] || inlist=0
        done < $makefile
    done

    echo _flux_core_commands=\"${commands% }\"
}

get_core_commands "$@"
