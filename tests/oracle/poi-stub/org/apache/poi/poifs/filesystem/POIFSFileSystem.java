package org.apache.poi.poifs.filesystem;

import java.nio.channels.FileChannel;

/** Minimal compile-time stub; see {@link Entry}. */
public class POIFSFileSystem implements java.io.Closeable {
    public POIFSFileSystem(FileChannel channel) {
    }

    @Override
    public void close() {
    }

    public DirectoryEntry getRoot() {
        throw new UnsupportedOperationException(
                "compound OLE decoding is not available in the parity oracle stub");
    }
}
