// strafejump: run markers (diamonds) and zone boxes, colored per vertex.
// Blended but depth tested, so walls hide them.
strafejump/marker
{
	nopicmip
	nomipmaps
	cull none
	{
		map *white
		blendFunc GL_SRC_ALPHA GL_ONE_MINUS_SRC_ALPHA
		rgbGen vertex
		alphaGen vertex
	}
}
