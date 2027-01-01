VARYING vec3 shellNormal;

void MAIN()
{
    float facing = clamp(abs(dot(normalize(shellNormal), CAMERA_DIRECTION)), 0.0, 1.0);
    float rim = pow(1.0 - facing, 3.0);
    float alpha = 0.05 + 0.6 * rim;
    FRAGCOLOR = vec4(mix(fillColor.rgb, rimColor.rgb, rim) * alpha, alpha);
}
