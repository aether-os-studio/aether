// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.security.smartcardio;

class PlatformPCSC {
    static final Throwable initException =
        new UnsupportedOperationException("Aether has no PC/SC service");

    static final int SCARD_PROTOCOL_T0 = 0x0001;
    static final int SCARD_PROTOCOL_T1 = 0x0002;
    static final int SCARD_PROTOCOL_RAW = 0x0004;
}
