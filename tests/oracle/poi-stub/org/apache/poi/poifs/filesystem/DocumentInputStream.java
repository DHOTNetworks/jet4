package org.apache.poi.poifs.filesystem;

import java.io.IOException;
import java.io.InputStream;

/** Minimal compile-time stub; see {@link Entry}. */
public class DocumentInputStream extends InputStream {
    public DocumentInputStream(DocumentEntry entry) {
    }

    @Override
    public int read() throws IOException {
        throw new IOException("compound OLE decoding is not available in the parity oracle stub");
    }
}
