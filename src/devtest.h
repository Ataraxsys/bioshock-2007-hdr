static void devtest(void)
{
    ID3D10Texture2D *bb, *q; D3D10_TEXTURE2D_DESC t; D3D10_MAPPED_TEXTURE2D m; int k; FILE *f = fopen("dump.trig", "rb");
    if (!f) return; fclose(f); remove("dump.trig");
    for (k = 0; k < 2; k++) {
        if (k) o_GetBuffer(g_sc, 0, &IID_ID3D10Texture2D, (void **)&bb); else { bb = g_back; ID3D10Texture2D_AddRef(bb); }
        ID3D10Texture2D_GetDesc(bb, &t); t.Usage = D3D10_USAGE_STAGING; t.BindFlags = 0; t.CPUAccessFlags = D3D10_CPU_ACCESS_READ; t.MiscFlags = 0;
        if (SUCCEEDED(o_CreateTexture2D(g_dev, &t, 0, &q))) {
            o_CopyResource(g_dev, (ID3D10Resource *)q, (ID3D10Resource *)bb);
            if (SUCCEEDED(ID3D10Texture2D_Map(q, 0, D3D10_MAP_READ, 0, &m))) {
                f = fopen(k ? "dump_out.raw.tmp" : "dump_game.raw", "wb"); for (UINT y = 0; y < t.Height; y++) fwrite((BYTE *)m.pData + y * m.RowPitch, 8, t.Width, f); fclose(f);
                if (k) rename("dump_out.raw.tmp", "dump_out.raw");
                ID3D10Texture2D_Unmap(q, 0);
            }
            ID3D10Texture2D_Release(q);
        }
        ID3D10Texture2D_Release(bb);
    }
}
