// Writes small images with the ImageIO writers of the Java standard library.
// usage: java MakeImages.java <out dir>
import java.awt.image.BufferedImage;
import java.awt.image.IndexColorModel;
import java.io.File;
import javax.imageio.IIOImage;
import javax.imageio.ImageIO;
import javax.imageio.ImageWriteParam;
import javax.imageio.ImageWriter;
import javax.imageio.plugins.bmp.BMPImageWriteParam;
import javax.imageio.stream.ImageOutputStream;

public class MakeImages {
    public static void main(String[] args) throws Exception {
        String dir = args[0];
        BufferedImage rgb = new BufferedImage(3, 2, BufferedImage.TYPE_INT_RGB);
        for (int y = 0; y < 2; y++)
            for (int x = 0; x < 3; x++)
                rgb.setRGB(x, y, (x * 80) << 16 | (y * 120) << 8 | 0x40);
        ImageIO.write(rgb, "bmp", new File(dir, "rgb_3x2.bmp"));
        ImageIO.write(rgb, "tiff", new File(dir, "rgb_3x2.tif"));
        BufferedImage gray = new BufferedImage(4, 4, BufferedImage.TYPE_BYTE_GRAY);
        for (int y = 0; y < 4; y++)
            for (int x = 0; x < 4; x++)
                gray.getRaster().setSample(x, y, 0, x * 16 + y * 64);
        ImageIO.write(gray, "bmp", new File(dir, "gray_4x4.bmp"));
        // 1 bit: a table of 2 colors and rows of 1 bit a pixel
        BufferedImage mono = new BufferedImage(5, 3, BufferedImage.TYPE_BYTE_BINARY);
        for (int x = 0; x < 5; x++)
            mono.getRaster().setSample(x, x % 3, 0, 1);
        ImageIO.write(mono, "bmp", new File(dir, "mono_5x3.bmp"));
        // 4 bits: a table of 16 colors
        byte[] r = new byte[16], g = new byte[16], b = new byte[16];
        for (int i = 0; i < 16; i++) {
            r[i] = (byte) (i * 16);
            g[i] = (byte) (255 - i * 16);
            b[i] = (byte) (i * 8);
        }
        BufferedImage nibble = new BufferedImage(3, 2, BufferedImage.TYPE_BYTE_BINARY, new IndexColorModel(4, 16, r, g, b));
        for (int y = 0; y < 2; y++)
            for (int x = 0; x < 3; x++)
                nibble.getRaster().setSample(x, y, 0, x + y * 3);
        ImageIO.write(nibble, "bmp", new File(dir, "nibble_3x2.bmp"));
        // 16 bits, 5-6-5: the masks of BI_BITFIELDS
        BufferedImage rgb565 = new BufferedImage(2, 2, BufferedImage.TYPE_USHORT_565_RGB);
        rgb565.setRGB(0, 0, 0xff0000);
        rgb565.setRGB(1, 1, 0x00ff00);
        ImageIO.write(rgb565, "bmp", new File(dir, "rgb565_2x2.bmp"));
        // rows from the top: a negative height
        ImageWriter writer = ImageIO.getImageWritersByFormatName("bmp").next();
        BMPImageWriteParam param = (BMPImageWriteParam) writer.getDefaultWriteParam();
        param.setTopDown(true);
        try (ImageOutputStream out = ImageIO.createImageOutputStream(new File(dir, "top_down_3x2.bmp"))) {
            writer.setOutput(out);
            writer.write(null, new IIOImage(rgb, null, null), param);
        }
        writer.dispose();
    }
}
