savedcmd_targetdm.mod := printf '%s\n'   targetdm.o | awk '!x[$$0]++ { print("./"$$0) }' > targetdm.mod
