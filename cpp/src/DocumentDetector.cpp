#include <DocumentDetector.h>
#include <ColorSimplificationTransform.h>
#include <Utils.h>
#include <jsoncons/json.hpp>
#include <algorithm>
#include <cmath>
#include <vector>

using namespace detector;
using namespace cv;
using namespace std;

DocumentDetector::DocumentDetector(cv::Mat &bitmap, int resizeThreshold, int imageRotation, double scale)
{
    image = bitmap;
    DocumentDetector::resizeThreshold = resizeThreshold;
    DocumentDetector::imageRotation = imageRotation;
    DocumentDetector::scale = scale;
}
DocumentDetector::DocumentDetector(cv::Mat &bitmap, int resizeThreshold, int imageRotation)
{
    image = bitmap;
    DocumentDetector::resizeThreshold = resizeThreshold;
    DocumentDetector::imageRotation = imageRotation;
}

DocumentDetector::DocumentDetector(int resizeThreshold, int imageRotation, double scale)
{
    DocumentDetector::resizeThreshold = resizeThreshold;
    DocumentDetector::imageRotation = imageRotation;
    DocumentDetector::scale = scale;
}
DocumentDetector::DocumentDetector(int resizeThreshold, int imageRotation)
{
    DocumentDetector::resizeThreshold = resizeThreshold;
    DocumentDetector::imageRotation = imageRotation;
}

DocumentDetector::DocumentDetector()
{
}

DocumentDetector::~DocumentDetector()
{
}

void DocumentDetector::updateOptions(std::string _options) {
    if (!_options.empty()) {
        jsoncons::json j = jsoncons::json::parse(_options);

        if (j.contains("areaScaleMinFactor")) {
             options.areaScaleMinFactor = j["areaScaleMinFactor"].as<double>();
        }
        if (j.contains("expectedAreaFactor")) {
             options.expectedAreaFactor = j["expectedAreaFactor"].as<double>();
        }
        if (j.contains("expectedMaxCosine")) {
             options.expectedMaxCosine = j["expectedMaxCosine"].as<double>();
        }
        if (j.contains("expectedOptimalMaxCosine")) {
             options.expectedOptimalMaxCosine = j["expectedOptimalMaxCosine"].as<double>();
        }
        if (j.contains("minDistanceFromBorderFactor")) {
             options.minDistanceFromBorderFactor = j["minDistanceFromBorderFactor"].as<double>();
        }
        if (j.contains("contoursApproxEpsilonFactor")) {
             options.contoursApproxEpsilonFactor = j["contoursApproxEpsilonFactor"].as<double>();
        }
        if (j.contains("borderSize")) {
             options.borderSize = j["borderSize"].as<double>();
        }
    }
}

void sortPoints(std::vector<cv::Point> &points)
{
    std::sort(points.begin(), points.end(),
              [](Point const &a, Point const &b)
              { return a.y < b.y; });
    std::sort(points.begin(), points.begin() + 2,
              [](Point const &a, Point const &b)
              { return a.x < b.x; });
    std::sort(points.begin() + 2, points.end(),
              [](Point const &a, Point const &b)
              { return a.x > b.x; });
}

double angle(cv::Point pt1, cv::Point pt2, cv::Point pt0)
{
    double dx1 = pt1.x - pt0.x;
    double dy1 = pt1.y - pt0.y;
    double dx2 = pt2.x - pt0.x;
    double dy2 = pt2.y - pt0.y;
    return (dx1 * dx2 + dy1 * dy2) /
           sqrt((dx1 * dx1 + dy1 * dy1) * (dx2 * dx2 + dy2 * dy2) + 1e-10);
}

double getContourSortFactor(PointAreaMaxCosMeanCosWeight contour) {
    return std::get<1>(contour) + (double)std::get<4>(contour) * (1 - std::get<2>(contour));
}
bool sortByArea(PointAreaMaxCosMeanCosWeight contour1, PointAreaMaxCosMeanCosWeight contour2)
{
    return (getContourSortFactor(contour1) > getContourSortFactor(contour2));
}

bool computeIntersection(const Vec4i &line1, const Vec4i &line2, Point &r)
{
    Point o1(line1[0], line1[1]);
    Point p1(line1[2], line1[3]);
    Point o2(line2[0], line2[1]);
    Point p2(line2[2], line2[3]);

    float angle1 = abs(atan2(o1.y - p1.y, o1.x - p1.x));
    float angle2 = abs(atan2(o2.y - p2.y, o2.x - p2.x));
    if (abs(angle1 - angle2) < 0.4)
    {
        return false;
    }
    Point x = o2 - o1;
    Point d1 = p1 - o1;
    Point d2 = p2 - o2;

    float cross = d1.x * d2.y - d1.y * d2.x;

    if (std::abs(cross) < 1e-5f) {
        return false;
    }
    double t1 = (x.x * d2.y - x.y * d2.x) / cross;
    r = o1 + d1 * t1;
    if (r.x >= 0 && r.y >= 0)
    {
        return true;
    }
    return false;
}

vector<vector<Point>> clusterIntersectionPoints(const vector<Vec4i> &lines, float maxDistance)
{
    vector<vector<Point>> clusters;
    size_t numLines = lines.size();

    for (size_t i = 0; i < numLines; ++i)
    {
        for (size_t j = i + 1; j < numLines; ++j)
        {
            Point intersection;
            if (computeIntersection(lines[i], lines[j], intersection))
            {
                bool clustered = false;
                for (auto &cluster : clusters)
                {
                    for (const auto &point : cluster)
                    {
                        if (norm(point - intersection) < maxDistance)
                        {
                            cluster.push_back(intersection);
                            clustered = true;
                            break;
                        }
                    }
                    if (clustered)
                        break;
                }
                if (!clustered)
                {
                    clusters.push_back({intersection});
                }
            }
        }
    }

    return clusters;
}

void DocumentDetector::findSquares(cv::Mat srcGray, double scaledWidth, double scaledHeight,
                                   std::vector<PointAreaMaxCosMeanCosWeight> &squares, cv::Mat drawImage, bool drawContours, float weight)
{
    int marge = static_cast<int>(scaledWidth * options.minDistanceFromBorderFactor) + static_cast<int>(std::max(0.0f, options.borderSize - 4.0f));
    std::vector<std::vector<cv::Point>> contours;
    vector<Vec4i> hierarchy;
    cv::findContours(srcGray, contours, hierarchy, cv::RETR_TREE, cv::CHAIN_APPROX_SIMPLE);

    std::sort(contours.begin(), contours.end(), compareContourAreas);
    std::vector<Point> approx;
    double maxAllowedArea = (scaledWidth - 2 * options.borderSize) * (scaledHeight - 2 * options.borderSize) * 0.97;
    for (size_t i = 0; i < contours.size(); i++)
    {
        std::vector<Point> contour = contours[i];
        double arcLength = cv::arcLength(contour, true);
        double area = cv::contourArea(contour);
        if (arcLength < 80 || area < (scaledWidth * scaledHeight) * options.areaScaleMinFactor || area >= maxAllowedArea)
        {
            continue;
        }

        double epsilon = arcLength * options.contoursApproxEpsilonFactor;
        cv::approxPolyDP(contour, approx, epsilon, true);

        if (approx.size() == 4 && cv::isContourConvex(approx))
        {
            bool shouldIgnore = false;
            for (const cv::Point &p : approx)
            {
                if (p.x < marge || p.x >= scaledWidth - marge || p.y < marge || p.y >= scaledHeight - marge)
                {
                    shouldIgnore = true;
                    break;
                }
            }
            if (shouldIgnore)
            {
                continue;
            }

            double maxCosine = 0.0;
            double minCosine = 100.0;
            double meanCosine = 0;
            for (int j = 2; j < 6; j++)
            {
                double cosine = std::abs(angle(approx[j % 4], approx[j - 2], approx[(j - 1) % 4]));
                maxCosine = std::max(maxCosine, cosine);
                minCosine = std::min(minCosine, cosine);
                meanCosine += cosine;
            }
            if (maxCosine < options.expectedMaxCosine)
            {
                if (options.houghLinesThreshold > 0)
                {
                    Mat houghLines = Mat(srcGray.rows, srcGray.cols, CV_8U, cv::Scalar(0, 0, 0));
                    cv::polylines(houghLines, contour, true, Scalar(255, 0, 0), 5, 8);

                    vector<Vec4i> lineSegments;
                    cv::HoughLinesP(houghLines, lineSegments, 1, CV_PI / 180, options.houghLinesThreshold, options.houghLinesMinLineLength, options.houghLinesMaxLineGap);

                    if (drawContours)
                    {
                        int distance = 1000;
                        for (const auto &l : lineSegments)
                        {
                            double diff = atan2(l[1] - l[3], l[0] - l[2]);
                            int x3 = l[0] + distance * cos(diff);
                            int y3 = l[1] + distance * sin(diff);
                            int x4 = l[0] - distance * cos(diff);
                            int y4 = l[1] - distance * sin(diff);
                            cv::line(drawImage, Point(x3, y3), Point(x4, y4), Scalar(255, 255, 255), 1, cv::LINE_8);
                        }
                    }
                    int maxDistance = min(scaledWidth, scaledHeight) / 10.0;
                    vector<vector<Point>> intersectionClusters = clusterIntersectionPoints(lineSegments, maxDistance);

                    if (drawContours) {
                        for (size_t k = 0; k < intersectionClusters.size(); ++k)
                        {
                            circle(drawImage, intersectionClusters[k][0], 4, Scalar(0, 255, 0), FILLED);
                        }
                    }
                    if (intersectionClusters.size() == 4)
                    {
                        approx[0] = intersectionClusters[0][0];
                        approx[1] = intersectionClusters[1][0];
                        approx[2] = intersectionClusters[2][0];
                        approx[3] = intersectionClusters[3][0];
                        if (drawContours)
                        {
                            sortPoints(approx);
                        }
                    }
                }
                squares.push_back(std::make_tuple(approx, area, maxCosine, meanCosine / 4.0, weight));

                if (drawContours)
                {
                    cv::polylines(drawImage, approx, true, Scalar(0, 255, 0), 1, 8);
                    cv::polylines(drawImage, contour, true, Scalar(255, 0, 0), 1, 8);
                }
            }
        }
    }
}

std::string DocumentDetector::scanPointToJSON()
{
    vector<vector<cv::Point>> result = scanPoint();
    jsoncons::json jsonResult(jsoncons::json_array_arg);
    for (const auto &points : result)
    {
        jsoncons::json jsonResult1(jsoncons::json_array_arg);
        for (const auto &point : points)
        {
            jsonResult1.push_back(jsoncons::json(jsoncons::json_array_arg, {point.x, point.y}));
        }
        jsonResult.push_back(jsonResult1);
    }
    std::string s;
    encode_json(jsonResult, s, jsoncons::indenting::no_indent);
    return s;
}

vector<vector<cv::Point>> DocumentDetector::scanPoint()
{
    Mat edged;
    vector<vector<cv::Point>> result = scanPoint(edged);
    return result;
}
vector<vector<cv::Point>> DocumentDetector::scanPoint(Mat &edged)
{
    resizedImage = resizeImageMax();
    return scanPoint(edged, resizedImage, false);
}
vector<vector<cv::Point>> DocumentDetector::scanPoint(Mat &edged, Mat &image)
{
    return scanPoint(edged, image, false);
}

void correctGamma(const Mat &img, const Mat &dest, const double gamma_)
{
    CV_Assert(gamma_ >= 0);
    Mat lookUpTable(1, 256, CV_8U);
    uchar *p = lookUpTable.ptr();
    for (int i = 0; i < 256; ++i)
        p[i] = saturate_cast<uchar>(pow(i / 255.0, gamma_) * 255.0);

    LUT(img, lookUpTable, dest);
}

DocumentDetector::PageSplitResult DocumentDetector::detectGutterAndSplit(const Mat& input,
                                      float minPageWidthRatio,
                                      int blurSize)
{
    CV_Assert(!input.empty());

    Mat gray;
    if (input.channels() == 3)
        cvtColor(input, gray, COLOR_BGR2GRAY);
    else if (input.channels() == 4)
        cvtColor(input, gray, COLOR_BGRA2GRAY);
    else
        gray = input.clone();

    GaussianBlur(gray, gray, Size(blurSize, blurSize), 0);

    Mat gradX;
    Sobel(gray, gradX, CV_32F, 1, 0, 3);
    gradX = abs(gradX);

    Mat columnEnergy;
    reduce(gradX, columnEnergy, 0, REDUCE_SUM, CV_32F);

    vector<float> energy(columnEnergy.cols);
    for (int i = 0; i < columnEnergy.cols; i++)
        energy[i] = columnEnergy.at<float>(0, i);

    const int smoothRadius = 15;
    vector<float> smoothEnergy(energy.size(), 0);

    for (int i = 0; i < energy.size(); i++) {
        float sum = 0;
        int count = 0;
        for (int j = -smoothRadius; j <= smoothRadius; j++) {
            int idx = i + j;
            if (idx >= 0 && idx < energy.size()) {
                sum += energy[idx];
                count++;
            }
        }
        smoothEnergy[i] = sum / count;
    }

    int width = input.cols;
    int searchMin = width * 0.25;
    int searchMax = width * 0.75;

    int gutterX = -1;
    float bestScore = FLT_MAX;

    for (int i = searchMin; i < searchMax; i++) {
        if (smoothEnergy[i] < bestScore) {
            bestScore = smoothEnergy[i];
            gutterX = i;
        }
    }

    DocumentDetector::PageSplitResult result;
    result.gutterX = gutterX;

    if (gutterX < 0)
        return result;

    int minWidth = static_cast<int>(width * minPageWidthRatio);

    if (gutterX > minWidth) {
        result.leftPage = cv::Rect(0, 0, gutterX, input.rows);
        result.hasLeft = true;
    }

    if (width - gutterX > minWidth) {
        result.rightPage = cv::Rect(gutterX, 0, width - gutterX, input.rows);
        result.hasRight = true;
    }

    result.foundGutter = (gutterX >= 0) && (result.hasLeft || result.hasRight);

    return result;
}

static double computeMatMedian(const cv::Mat &gray)
{
    cv::Mat small;
    if (gray.cols > 160 || gray.rows > 160) {
        cv::resize(gray, small, cv::Size(80, 80), 0, 0, cv::INTER_AREA);
    } else {
        small = gray;
    }
    std::vector<uchar> vals;
    vals.assign(small.datastart, small.dataend);
    if (vals.empty()) return 128.0;
    size_t mid = vals.size() / 2;
    std::nth_element(vals.begin(), vals.begin() + mid, vals.end());
    return static_cast<double>(vals[mid]);
}

vector<vector<cv::Point>> DocumentDetector::scanPoint(Mat &edged, Mat &image, bool drawContours)
{
    if (image.empty())
    {
        resizedImage = resizeImageMax();
        image = resizedImage;
    }

    if (imageRotation != 0)
    {
        switch (imageRotation)
        {
        case 90:
            rotate(image, image, ROTATE_90_CLOCKWISE);
            break;
        case 180:
            rotate(image, image, ROTATE_180);
            break;
        default:
            rotate(image, image, ROTATE_90_COUNTERCLOCKWISE);
            break;
        }
    }

    Size size = image.size();
    double width = size.width;
    double height = size.height;
    std::vector<PointAreaMaxCosMeanCosWeight> foundSquares;
    cv::Mat temp1;
    cv::Mat temp2;
    if (options.medianBlurValue > 0) {
        int k = static_cast<int>(options.medianBlurValue) | 1;
        medianBlur(image, temp1, k);
    } else {
        temp1 = image;
    }

    cv::Mat dilateStruct = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(1, (int)options.dilateAnchorSize), std::max(1, (int)options.dilateAnchorSize)));
    cv::Mat morphologyStruct = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(std::max(1, (int)options.morphologyAnchorSize), std::max(1, (int)options.morphologyAnchorSize)));

    int weight = 3000000;
    bool foundOptimal = false;

    // 階段一：先進行灰階 + CLAHE局部對比增強 + 雙邊濾波去雜訊（對低對比桌面與陰影極為有效）
    cv::Mat grayBase;
    if (temp1.channels() == 4) {
        cv::cvtColor(temp1, grayBase, cv::COLOR_BGRA2GRAY);
    } else if (temp1.channels() == 3) {
        cv::cvtColor(temp1, grayBase, cv::COLOR_BGR2GRAY);
    } else {
        grayBase = temp1;
    }

    cv::Mat claheGray;
    cv::Ptr<cv::CLAHE> clahe = cv::createCLAHE(2.5, cv::Size(8, 8));
    clahe->apply(grayBase, claheGray);

    cv::Mat smoothGray;
    if (options.bilateralFilterValue > 0) {
        cv::bilateralFilter(claheGray, smoothGray, 7, 50, 50);
    } else {
        cv::GaussianBlur(claheGray, smoothGray, cv::Size(5, 5), 0);
    }

    // 1A. 動態 Auto-Canny（依畫面亮度自動決定高低門檻）
    double med = computeMatMedian(smoothGray);
    int autoLow = std::max(10, static_cast<int>(0.55 * med));
    int autoHigh = std::min(255, static_cast<int>(1.35 * med));
    cv::Canny(smoothGray, edged, autoLow, autoHigh);
    cv::morphologyEx(edged, edged, cv::MORPH_CLOSE, morphologyStruct);
    cv::dilate(edged, edged, dilateStruct);
    findSquares(edged, width, height, foundSquares, image, drawContours, (weight--));
    if (!foundSquares.empty()) {
        std::sort(foundSquares.begin(), foundSquares.end(), sortByArea);
        auto firstContour = foundSquares[0];
        if (std::get<2>(firstContour) < options.expectedOptimalMaxCosine && std::get<1>(firstContour) > (width * height * options.expectedAreaFactor)) {
            foundOptimal = true;
        }
    }

    // 1B. 自適應二值化偵測（專門應對「淺色桌子放白紙」與陰影干擾）
    if (!foundOptimal) {
        int blockSize = std::max(15, static_cast<int>(std::min(width, height) / 14.0) | 1);
        for (int cVal : {6, 12}) {
            cv::adaptiveThreshold(smoothGray, edged, 255, cv::ADAPTIVE_THRESH_GAUSSIAN_C, cv::THRESH_BINARY, blockSize, cVal);
            cv::morphologyEx(edged, edged, cv::MORPH_CLOSE, morphologyStruct);
            cv::dilate(edged, edged, dilateStruct);
            findSquares(edged, width, height, foundSquares, image, drawContours, (weight--));
            if (!foundSquares.empty()) {
                std::sort(foundSquares.begin(), foundSquares.end(), sortByArea);
                auto firstContour = foundSquares[0];
                if (std::get<2>(firstContour) < options.expectedOptimalMaxCosine && std::get<1>(firstContour) > (width * height * options.expectedAreaFactor)) {
                    foundOptimal = true;
                    break;
                }
            }
        }
    }

    // 階段二：保留原本多通道 + 多閾值 Canny 掃描做為高可靠後援
    if (!foundOptimal) {
        int channelsCount = std::min(image.channels(), 3);
        int i = channelsCount - 1;
        int minI = 0;
        if (options.useChannel >= 0)
        {
            channelsCount = 1;
            i = options.useChannel;
            minI = options.useChannel;
        }
        for (; i >= minI; i--)
        {
            cv::extractChannel(temp1, temp2, i);

            cv::threshold(temp2, edged, options.thresh, options.threshMax, cv::THRESH_BINARY);
            cv::morphologyEx(edged, edged, cv::MORPH_CLOSE, morphologyStruct);
            cv::dilate(edged, edged, dilateStruct);
            findSquares(edged, width, height, foundSquares, image, drawContours, (weight--));
            if (!foundSquares.empty())
            {
                std::sort(foundSquares.begin(), foundSquares.end(), sortByArea);
                auto firstContour = foundSquares[0];
                if (std::get<2>(firstContour) < options.expectedOptimalMaxCosine && std::get<1>(firstContour) > (width * height * options.expectedAreaFactor))
                {
                    break;
                }
            }

            int t = 60;
            while (t >= 10)
            {
                cv::Canny(temp2, edged, t * options.cannyFactor, options.cannyFactor * t * 2);
                cv::dilate(edged, edged, dilateStruct);
                findSquares(edged, width, height, foundSquares, image, drawContours, (weight--));
                if (!foundSquares.empty())
                {
                    std::sort(foundSquares.begin(), foundSquares.end(), sortByArea);
                    auto firstContour = foundSquares[0];
                    if (std::get<2>(firstContour) < options.expectedOptimalMaxCosine && std::get<1>(firstContour) > (width * height * options.expectedAreaFactor))
                    {
                        i = minI;
                        break;
                    }
                }
                t -= 10;
            }
        }
    }

    if (!foundSquares.empty())
    {
        std::sort(foundSquares.begin(), foundSquares.end(), sortByArea);
        int borderSize = options.borderSize;
        std::vector<std::vector<Point>> result;
        for (int i = 0; i < 1; i++)
        {
            std::vector<Point> points = std::get<0>(foundSquares[i]);
            for (int j = 0; j < points.size(); j++)
            {
                if (borderSize > 0)
                {
                    points[j] -= Point(borderSize, borderSize);
                }
                points[j] *= resizeScale * scale;
            }
            sortPoints(points);
            result.push_back(points);
        }

        return result;
    }
    return vector<vector<Point>>();
}

Mat DocumentDetector::resizeImageToSize(int size)
{
    int width = image.cols;
    int height = image.rows;
    int borderSize = options.borderSize;
    if (resizeThreshold > 0 && size > resizeThreshold)
    {
        double widthCoef = width / (double)resizeThreshold;
        double heightCoef = height / (double)resizeThreshold;
        double aspectCoef = std::max(widthCoef, heightCoef);
        resizeScale = aspectCoef;
        width = std::floor(width / aspectCoef);
        height = std::floor(height / aspectCoef);
        Size targetSize(width, height);
        Mat resizedBitmap;
        resize(image, resizedBitmap, targetSize);
        if (borderSize > 0)
        {
            copyMakeBorder(resizedBitmap, resizedBitmap, borderSize, borderSize, borderSize, borderSize, BORDER_CONSTANT, Scalar(0, 0, 0));
        }
        return resizedBitmap;
    }
    if (borderSize > 0)
    {
        Mat resizedBitmap;
        copyMakeBorder(image, resizedBitmap, borderSize, borderSize, borderSize, borderSize, BORDER_CONSTANT, Scalar(0, 0, 0));
        return resizedBitmap;
    }
    return image.clone();
}
Mat DocumentDetector::resizeImage()
{
    int width = image.cols;
    int height = image.rows;
    int minSize = min(width, height);
    return resizeImageToSize(minSize);
}
Mat DocumentDetector::resizeImageMax()
{
    int width = image.cols;
    int height = image.rows;
    int maxSize = max(width, height);
    return resizeImageToSize(maxSize);
}

std::vector<std::string> split(const std::string& str, const std::string& token) {
    vector<std::string>result;
    std::string toSplit(str);
    while(toSplit.size()){
        int index = toSplit.find(token);
        if(index!=string::npos){
            result.push_back(toSplit.substr(0,index));
            toSplit = toSplit.substr(index+token.size());
            if(toSplit.size()==0)result.push_back(toSplit);
        }else{
            result.push_back(toSplit);
            break;
        }
    }
    return result;
}

static void applyShadowRemovalBW(cv::Mat &srcMat, bool useRGB)
{
    int channels = srcMat.channels();
    cv::Mat gray;
    if (channels == 4) {
        cv::cvtColor(srcMat, gray, useRGB ? cv::COLOR_RGBA2GRAY : cv::COLOR_BGRA2GRAY);
    } else if (channels == 3) {
        cv::cvtColor(srcMat, gray, useRGB ? cv::COLOR_RGB2GRAY : cv::COLOR_BGR2GRAY);
    } else {
        gray = srcMat.clone();
    }

    // 降採樣快速估算紙張光照背景，大幅加速且支援千萬畫素照片
    int smallW = std::max(64, gray.cols / 4);
    int smallH = std::max(64, gray.rows / 4);
    cv::Mat smallGray, smallBg, bg;
    cv::resize(gray, smallGray, cv::Size(smallW, smallH), 0, 0, cv::INTER_AREA);
    int kSize = std::max(15, (std::min(smallW, smallH) / 18) | 1);
    cv::Mat morphKernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(kSize, kSize));
    cv::morphologyEx(smallGray, smallBg, cv::MORPH_CLOSE, morphKernel);
    cv::GaussianBlur(smallBg, smallBg, cv::Size(kSize, kSize), 0);
    cv::resize(smallBg, bg, gray.size(), 0, 0, cv::INTER_LINEAR);

    // 除法正規化：扣除手機/手部陰影，保留文字邊緣平滑度
    cv::Mat norm;
    cv::divide(gray, bg, norm, 255.0);

    // 溫和銳化文字邊緣
    cv::Mat blurred, sharpened;
    cv::GaussianBlur(norm, blurred, cv::Size(0, 0), 1.5);
    cv::addWeighted(norm, 1.45, blurred, -0.45, 0, sharpened);

    // 高對比漂白曲線：[90..215] -> [0..255]
    cv::Mat bw;
    sharpened.convertTo(bw, CV_8U, 255.0 / 125.0, -90.0 * 255.0 / 125.0);

    if (channels == 1) {
        srcMat = bw;
    } else if (channels == 3) {
        cv::cvtColor(bw, srcMat, cv::COLOR_GRAY2BGR);
    } else if (channels == 4) {
        std::vector<cv::Mat> ch(4);
        cv::split(srcMat, ch);
        cv::Mat out;
        cv::cvtColor(bw, out, cv::COLOR_GRAY2BGRA);
        std::vector<cv::Mat> outCh(4);
        cv::split(out, outCh);
        outCh[3] = ch[3];
        cv::merge(outCh, srcMat);
    }
}

void DocumentDetector::applyTransforms(Mat &srcMat, std::string transforms, bool useRGB, CropColorLayout layout)
{
    if (srcMat.empty() || transforms.empty()) {
        return;
    }

    try {
        std::vector<std::string> transformArray = split(transforms, "|");
        for (size_t i = 0; i < transformArray.size(); i++)
        {
            std::string transform = transformArray[i];
            std::vector<std::string> options = split(transform, "_");

            if (!options.empty() && options[0] == "whitepaper")
            {
                if (options.size() <= 2) {
                    try {
                        cleanColorTransform(srcMat, options.size() == 2 ? options[1] : std::string(), useRGB, layout);
                    } catch (const std::exception &) {
                    }
                }
            }
            else if (transform == "adaptive_bw")
            {
                try {
                    applyShadowRemovalBW(srcMat, useRGB || layout != CropColorLayout::Standalone);
                } catch (const std::exception &) {
                }
            }
            else if (transform.rfind("enhance", 0) == 0)
            {
                try {
                    int ch = srcMat.channels();
                    if (ch == 1) {
                        cv::Mat blurred;
                        cv::GaussianBlur(srcMat, blurred, cv::Size(0, 0), 1.5);
                        cv::addWeighted(srcMat, 1.4, blurred, -0.4, 0, srcMat);
                    } else {
                        cv::Mat work3;
                        cv::Mat alpha;
                        bool isRGBA = useRGB || layout != CropColorLayout::Standalone;
                        if (ch == 4) {
                            std::vector<cv::Mat> planes(4);
                            cv::split(srcMat, planes);
                            alpha = planes[3];
                            cv::cvtColor(srcMat, work3, isRGBA ? cv::COLOR_RGBA2RGB : cv::COLOR_BGRA2BGR);
                        } else {
                            work3 = srcMat;
                        }
                        cv::detailEnhance(work3, work3, 10, 0.25f);
                        cv::Mat blurred;
                        cv::GaussianBlur(work3, blurred, cv::Size(0, 0), 1.2);
                        cv::addWeighted(work3, 1.28, blurred, -0.28, 0, work3);
                        if (ch == 4) {
                            cv::Mat out4;
                            cv::cvtColor(work3, out4, isRGBA ? cv::COLOR_RGB2RGBA : cv::COLOR_BGR2BGRA);
                            std::vector<cv::Mat> outPlanes(4);
                            cv::split(out4, outPlanes);
                            outPlanes[3] = alpha;
                            cv::merge(outPlanes, srcMat);
                        }
                    }
                }
                catch (const std::exception &) {
                }
            }
            else if (transform.rfind("color", 0) == 0)
            {
                int resizeThreshold = 100;
                int colorsFilterDistanceThreshold = 20;
                int distanceThreshold = 40;
                ColorSpace colorSpace = ColorSpace::HSV;
                ColorSpace paletteColorSpace = ColorSpace::BGR;
                int paletteNbColors = 5;
                try {
                    if (options.size() > 1) resizeThreshold = std::stoi(options[1]);
                    if (options.size() > 2) distanceThreshold = std::stoi(options[2]);
                    if (options.size() > 3) paletteNbColors = std::stoi(options[3]);
                    if (options.size() > 4) colorSpace = static_cast<ColorSpace>(std::stoi(options[4]));
                } catch (const std::exception &) {
                }
                try {
                    colorSimplificationTransform(srcMat, srcMat, useRGB, resizeThreshold, colorsFilterDistanceThreshold, distanceThreshold, paletteNbColors, colorSpace, paletteColorSpace);
                } catch (const std::exception &) {
                }
            }
        }
    }
    catch (const std::exception &)
    {
    }
}
