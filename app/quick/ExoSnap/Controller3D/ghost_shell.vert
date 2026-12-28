VARYING vec3 shellNormal;

void MAIN()
{
    shellNormal = NORMAL_MATRIX * NORMAL;
    POSITION = MODELVIEWPROJECTION_MATRIX * vec4(VERTEX, 1.0);
}
