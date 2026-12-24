// Writes small images with the ImageIO writers of the Java standard library.
// usage: java MakeImages.java <out dir>
import java.awt.image.BufferedImage;
import java.io.File;
import javax.imageio.ImageIO;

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
    }
}
