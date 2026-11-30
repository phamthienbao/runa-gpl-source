
uniform sampler2D texture;

varying highp vec2 v_texCoord;

void main()
{
	gl_FragColor = texture2D(texture, v_texCoord);
}
