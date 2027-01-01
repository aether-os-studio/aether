// SPDX-License-Identifier: GPL-2.0-only WITH Classpath-exception-2.0

package sun.print;

import javax.print.DocFlavor;
import javax.print.MultiDocPrintService;
import javax.print.PrintService;
import javax.print.PrintServiceLookup;
import javax.print.attribute.AttributeSet;

public final class PrintServiceLookupProvider extends PrintServiceLookup {
    @Override
    public PrintService[] getPrintServices() {
        return new PrintService[0];
    }

    @Override
    public PrintService[] getPrintServices(DocFlavor flavor, AttributeSet attributes) {
        return new PrintService[0];
    }

    @Override
    public MultiDocPrintService[] getMultiDocPrintServices(DocFlavor[] flavors,
                                                          AttributeSet attributes) {
        return new MultiDocPrintService[0];
    }

    @Override
    public PrintService getDefaultPrintService() {
        return null;
    }
}
