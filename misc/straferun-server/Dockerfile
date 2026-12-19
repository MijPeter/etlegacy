# The straferun game server: the oksii/etlegacy image, which keeps its start
# program (env settings, server config, maps from /maps, autorestart), with
# the etlded built from this branch and the straferun mod in place of theirs.
# Built and pushed by .github/workflows/straferun-mod.yml, whose image job
# fills the build context:
#   etlded                         Linux x86_64 server built from this branch
#   straferun/straferun_<v>.pk3    the mod pk3 with every platform's client libs
#   straferun/qagame.mp.x86_64.so  the mod's game library
ARG BASE_IMAGE=oksii/etlegacy:v2.86.0-13
FROM ${BASE_IMAGE}

COPY --chown=legacy:legacy --chmod=755 etlded /legacy/server/etlded
COPY --chown=legacy:legacy straferun/ /legacy/server/straferun/

# The start program appends these arguments to the server's command line. The
# engine applies every +set before it starts, so the server runs the mod.
CMD ["+set", "fs_game", "straferun"]
