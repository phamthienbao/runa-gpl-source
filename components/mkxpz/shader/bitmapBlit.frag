/* Shader for approximating the way RMXP does bitmap
 * blending via DirectDraw */

uniform sampler2D source;
uniform sampler2D destination;

uniform highp vec4 subRect;

uniform lowp float opacity;

varying highp vec2 v_texCoord;

void main()
{
	vec2 coor = v_texCoord;
	vec2 dstCoor = (coor - subRect.xy) * subRect.zw;

	vec4 srcFrag = texture2D(source, coor);
#ifdef RUNA_FBFETCH
	/* Runa patch #74: the destination pixel is read straight out of the
	 * framebuffer being drawn into. Same formula below, byte for byte; only
	 * where dstFrag comes from changes. dstCoor is left computed so the two
	 * variants stay one file (the compiler drops the dead uniform). */
	vec4 dstFrag = gl_LastFragData[0];
#else
	vec4 dstFrag = texture2D(destination, dstCoor);
#endif

	vec4 resFrag;

	float co1 = srcFrag.a * opacity;
	float co2 = dstFrag.a * (1.0 - co1);
	resFrag.a = co1 + co2;

	if (resFrag.a == 0.0)
		resFrag.rgb = srcFrag.rgb;
	else
		resFrag.rgb = (co1*srcFrag.rgb + co2*dstFrag.rgb) / resFrag.a;

	gl_FragColor = resFrag;
}
