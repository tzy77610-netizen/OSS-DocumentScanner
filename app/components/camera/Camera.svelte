<script context="module" lang="ts">
    import { SilentError } from '@akylas/nativescript-app-utils/error';
    import { NativeViewElementNode } from '@nativescript-community/svelte-native/dom';
    import { CameraView } from '@nativescript-community/ui-cameraview';
    import { Canvas, CanvasView, Paint, Style } from '@nativescript-community/ui-canvas';
    import { showMenu } from '@nativescript-community/ui-menu';
    import { showBottomSheet } from '@nativescript-community/ui-bottomsheet/svelte';
    import { confirm } from '@nativescript-community/ui-dialogs';
    import { AbsoluteLayout, AndroidActivityBackPressedEventData, Application, ApplicationSettings, EventData, Page, TouchGestureEventData, Utils, View, knownFolders, path } from '@nativescript/core';
    import { ImageSource } from '@nativescript/core/image-source';
    import { debounce, wrapNativeException } from '@nativescript/core/utils';
    import { showError } from '@shared/utils/showError';
    import { closeModal, navigate } from '@shared/utils/svelte/ui';
    import { createAutoScanHandler, createQRCodeCallback } from 'plugin-nativeprocessor';
    import { CropView } from 'plugin-nativeprocessor/CropView';
    import { onDestroy, onMount } from 'svelte';
    import { writable } from 'svelte/store';
    import { lc } from '~/helpers/locale';
    import { DocFolder, OCRDocument, PageData } from '~/models/OCRDocument';
    import { documentsService } from '~/services/documents';
    import {
        AUTO_SCAN_DELAY,
        AUTO_SCAN_DISTANCETHRESHOLD,
        AUTO_SCAN_DURATION,
        AUTO_SCAN_ENABLED,
        CROP_ENABLED,
        DEFAULT_FONT_CAM_MIRRORED,
        IMAGE_CONTEXT_OPTIONS,
        IMG_FORMAT,
        PREVIEW_RESIZE_THRESHOLD,
        SETTINGS_CAMERA_SETTINGS,
        SETTINGS_CAMERA_USER_DEFINED_RESOLUTION,
        SETTINGS_CROP_ENABLED,
        SETTINGS_FONT_CAM_MIRRORED,
        SETTINGS_IMAGE_EXPORT_FORMAT,
        getImageExportSettings
    } from '~/utils/constants';
    import { ZOOM_SLIDER_STEPS, clampZoom, percentToZoom, zoomToPercent } from '~/utils/cameraZoom';
    import { appIcon } from '~/utils/appIcons';
    import { toSurfaceRotation } from '~/utils/cameraOrientation';
    import { counterRotate } from '~/utils/svelte/actions';
    import { recycleImages } from '~/utils/images';
    import { confirmGoBack, goToDocumentAfterScan, hideLoading, onBackButton, processCameraImage, quickSaveImagesToDefault, requestCameraPermission, showLoading, showSettings } from '~/utils/ui';
    import { checkAvailableStorage } from '~/utils/utils';
    import { colors, orientationDegrees, shouldListenForSensorOrientation, startOnCam, windowInset } from '~/variables';
</script>

<script lang="ts">
    $: ({ colorBackground, colorOnBackground, colorOutlineVariant, colorPrimary } = $colors);

    let page: NativeViewElementNode<Page>;
    let cameraView: NativeViewElementNode<CameraView>;
    let focusRing: NativeViewElementNode<AbsoluteLayout>;
    let takPictureBtnCanvas: NativeViewElementNode<CanvasView>;
    let cropView: NativeViewElementNode<CropView>;

    const cameraOptionsStore = writable<{ aspectRatio: string; stretch: string; viewsize: string; pictureSize: string }>(
        JSON.parse(ApplicationSettings.getString(SETTINGS_CAMERA_SETTINGS, '{"aspectRatio":"4:3", "stretch":"aspectFit","viewsize":"limited", "pictureSize":null}'))
    );
    $: DEV_LOG && console.log('cameraOptions', JSON.stringify($cameraOptionsStore));
    const cropEnabled = ApplicationSettings.getBoolean(SETTINGS_CROP_ENABLED, CROP_ENABLED);
    const frontMirrored = ApplicationSettings.getBoolean(SETTINGS_FONT_CAM_MIRRORED, DEFAULT_FONT_CAM_MIRRORED);
    cameraOptionsStore.subscribe((newValue) => {
        ApplicationSettings.setString(SETTINGS_CAMERA_SETTINGS, JSON.stringify(newValue));
    });
    $: ({ aspectRatio, pictureSize, stretch, viewsize } = $cameraOptionsStore);

    export let document: OCRDocument = null;
    export let QRCodeOnly = false;
    export let onlyForOCR = false;
    export let folder: DocFolder = null;
    export let onClose: Function = null;

    let takingPicture = false;
    const previewResizeThreshold = ApplicationSettings.getNumber('previewResizeThreshold', PREVIEW_RESIZE_THRESHOLD);
    let flashMode = ApplicationSettings.getNumber('defaultFlashMode', 0);
    let zoom = 1;
    let torchEnabled = false;
    let torchSuspended = false;
    let batchMode = !onlyForOCR && ApplicationSettings.getBoolean('batchMode', false);
    const imageExportSettings = getImageExportSettings();
    const compressQuality = imageExportSettings.imageQuality;
    $: ApplicationSettings.setBoolean('batchMode', batchMode);

    let autoSaveGallery = ApplicationSettings.getBoolean('autoSaveGallery', false);
    $: ApplicationSettings.setBoolean('autoSaveGallery', autoSaveGallery);

    function toggleAutoSaveGallery() {
        resetIdleTimer();
        autoSaveGallery = !autoSaveGallery;
        batchMessage = `自動存圖: ${autoSaveGallery ? lc('on') : lc('off')}`;
        clearTimeout(batchMessageTimeout);
        batchMessageTimeout = setTimeout(() => (batchMessage = null), 1500);
    }

    // ---- 螢幕恆亮與長時間無操作省電模式（上滑解鎖） ----
    const IDLE_TIMEOUT_MS = 90000; // 90 秒無操作進入純黑省電模式
    let powerSavingMode = false;
    let idleTimer: ReturnType<typeof setTimeout>;
    let powerTouchStartY: number = null;

    function setKeepScreenOn(enable: boolean) {
        if (__ANDROID__) {
            try {
                const activity = Application.android.foregroundActivity || Application.android.startActivity;
                if (activity) {
                    const win = activity.getWindow();
                    const flag = android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON;
                    if (enable) {
                        win.addFlags(flag);
                    } else {
                        win.clearFlags(flag);
                    }
                }
            } catch (err) {
                DEV_LOG && console.warn('setKeepScreenOn error', err);
            }
        }
    }

    function clearIdleTimer() {
        if (idleTimer) {
            clearTimeout(idleTimer);
            idleTimer = null;
        }
    }

    function resetIdleTimer() {
        clearIdleTimer();
        if (!isVisible || powerSavingMode) {
            return;
        }
        idleTimer = setTimeout(() => {
            if (isVisible && !takingPicture && !powerSavingMode) {
                enterPowerSaving();
            } else if (isVisible && takingPicture) {
                resetIdleTimer();
            }
        }, IDLE_TIMEOUT_MS);
    }

    function enterPowerSaving() {
        clearIdleTimer();
        powerSavingMode = true;
        torchSuspended = true;
        setKeepScreenOn(false);
        stopPreview();
    }

    function exitPowerSaving() {
        if (!powerSavingMode) {
            return;
        }
        powerSavingMode = false;
        torchSuspended = false;
        setKeepScreenOn(true);
        startPreview();
        resetIdleTimer();
    }

    function onCameraActivity() {
        if (!powerSavingMode) {
            resetIdleTimer();
        }
    }

    function onPowerOverlayTouch(e: TouchGestureEventData) {
        if (!powerSavingMode) {
            return;
        }
        const action = e.action;
        if (action === 'down') {
            powerTouchStartY = e.getY();
        } else if (action === 'move' || action === 'up') {
            if (powerTouchStartY !== null && powerTouchStartY - e.getY() > 50) {
                powerTouchStartY = null;
                exitPowerSaving();
            } else if (action === 'up') {
                powerTouchStartY = null;
            }
        } else if (action === 'cancel') {
            powerTouchStartY = null;
        }
    }
    // ---------------------------------------------------

    async function showDocumentsList() {
        resetIdleTimer();
        if (startOnCam) {
            if (CARD_APP) {
                const CardsList = (await import('~/components/list/CardsList.svelte')).default;
                return navigate({ page: CardsList });
            } else {
                const DocumentsList = (await import('~/components/list/DocumentsList.svelte')).default;
                return navigate({ page: DocumentsList });
            }
        }
    }

    const glassSheet = __IOS__ && Utils.SDK_VERSION >= 26;

    async function showCameraSettings() {
        resetIdleTimer();
        try {
            const addedProps: any = __ANDROID__
                ? {
                      resolutions: cameraView.nativeView.getAllAvailablePictureSizes(),
                      currentResolution: cameraView.nativeView.getCurrentResolutionInfo()
                  }
                : {};
            const view = (await import('~/components/widgets/ImageProcessingSettingsBottomSheet.svelte')).default;
            await showBottomSheet({
                parent: page,
                view,
                detents: [{ fraction: 0.5 }, 'large'],
                keepStatusBarStyle: true,
                disableDimBackground: true,
                grabber: true,
                largestUndimmedDetentIndex: 0,
                transparent: glassSheet,
                userInterfaceStyle: glassSheet ? 'dark' : undefined,
                props: {
                    glass: glassSheet,
                    showCameraSettings: true,
                    cameraOptionsStore,
                    ...addedProps
                }
            });
        } catch (error) {
            showError(error);
        }
    }

    async function processAndAddImage(image: string | UIImage, autoScan = false, onlyForOCR = false) {
        let imageSource: ImageSource;
        try {
            showLoading(lc('computing'));
            let tempImagePath: string;
            if (typeof image === 'string') {
                tempImagePath = image;
            } else {
                imageSource = new ImageSource(image);
                const compressFormat = ApplicationSettings.getString(SETTINGS_IMAGE_EXPORT_FORMAT, IMG_FORMAT) as 'png' | 'jpeg' | 'jpg';
                tempImagePath = path.join(knownFolders.temp().path, `capture_${Date.now()}.${compressFormat}`);
                await imageSource.saveToFileAsync(tempImagePath, compressFormat, compressQuality);
                recycleImages(imageSource);
                imageSource = null;
            }

            return await processCameraImage({
                onlyForOCR,
                imagePath: tempImagePath,
                fileName: `cropedBitmap_${Date.now()}_${pagesToAdd.length}.${IMG_FORMAT}`,
                autoScan,
                onBeforeModalImport: () => {
                    torchSuspended = true;
                    clearIdleTimer();
                },
                onAfterModalImport: () => {
                    torchSuspended = false;
                    resetIdleTimer();
                },
                pagesToAdd
            });
        } finally {
            if (imageSource) {
                recycleImages(imageSource);
                imageSource = null;
            }
        }
    }

    function setNativeProperty(target, name: string, value) {
        if (__ANDROID__) {
            target[`set${name.charAt(0).toUpperCase()}${name.slice(1)}`](value);
        } else {
            target[name] = value;
        }
    }
    function setAutoScanEnabled(enabled: boolean) {
        DEV_LOG && console.log('setAutoScanEnabled', enabled, autoScanHandler, autoScanHandler?.enabled);
        if (autoScanHandler) {
            setNativeProperty(autoScanHandler, 'enabled', enabled);
        }
    }
    const CAPTURE_TIMEOUT = 10000;
    async function takePicture(autoScan = false) {
        resetIdleTimer();
        let captureTimer: ReturnType<typeof setTimeout>;
        try {
            DEV_LOG && console.log('takePicture', takingPicture, cameraOpened);
            if (takingPicture || !cameraOpened || powerSavingMode) {
                return;
            }
            if (!checkAvailableStorage(49999872)) {
                throw new SilentError(lc('not_enough_space'));
            }
            takingPicture = true;
            if (autoScanHandler) {
                setAutoScanEnabled(false);
            }
            DEV_LOG && console.log('takePicture', autoScan, actualFlashMode, pictureSize);
            const start = Date.now();
            await showLoading(lc('capturing'));
            const captureFormat = ApplicationSettings.getString(SETTINGS_IMAGE_EXPORT_FORMAT, IMG_FORMAT) || 'jpg';
            const { image } = await Promise.race([
                cameraView.nativeView.takePicture({
                    savePhotoToDisk: __ANDROID__,
                    pictureSize: pictureSize as any,
                    storageLocation: 'file:' + knownFolders.temp().path,
                    fileName: `capture_${Date.now()}.${captureFormat}`,
                    flashMode: actualFlashMode,
                    targetRotation: __ANDROID__ ? toSurfaceRotation($orientationDegrees) : undefined
                }),
                new Promise<never>((_resolve, reject) => {
                    captureTimer = setTimeout(() => reject(new Error(lc('capture_timeout'))), CAPTURE_TIMEOUT);
                })
            ]).finally(() => clearTimeout(captureTimer));
            const didAdd = await processAndAddImage(image, autoScan, onlyForOCR);
            DEV_LOG && console.log('takePicture got image', batchMode, !!image, !!didAdd, Date.now() - start, 'ms');
            if (didAdd) {
                if (onlyForOCR) {
                    return closeModal(didAdd);
                }
                if (batchMode) {
                    pagesToAdd = pagesToAdd;
                } else {
                    await saveCurrentDocument();
                }
            }
            DEV_LOG && console.log('takePicture done', didAdd);
        } catch (err) {
            await hideLoading();
            const error = wrapNativeException(err);
            if (__ANDROID__ && /(closed|submit|failed)/.test(error.message)) {
                DEV_LOG && console.warn('ignored error', error);
            } else {
                showError(error);
            }
        } finally {
            takingPicture = false;
            if (autoScanHandler && !powerSavingMode) {
                setAutoScanEnabled(true);
            }
            if (!previewStarted) {
                stopPreview(true);
            }
            hideLoading();
            resetIdleTimer();
        }
    }

    $: actualFlashMode = torchEnabled && !torchSuspended ? 4 : flashMode;
    function switchTorch() {
        resetIdleTimer();
        torchEnabled = !torchEnabled;
    }
    function toggleCamera() {
        resetIdleTimer();
        cameraView.nativeView.toggleCamera();
    }

    onMount(async () => {
        $shouldListenForSensorOrientation = true;

        onNavigatedTo();
        if (__ANDROID__) {
            Application.android.on(Application.android.activityBackPressedEvent, onAndroidBackButton);
        }
        Application.on(Application.backgroundEvent, onBackground);
        Application.on(Application.foregroundEvent, onForeground);
    });
    onDestroy(() => {
        $shouldListenForSensorOrientation = false;
        clearIdleTimer();
        setKeepScreenOn(false);
        document = null;
        if (autoScanHandler) {
            setNativeProperty(autoScanHandler, 'enabled', false);
            autoScanHandler = null;
        }
        if (processor) {
            setNativeProperty(processor, 'autoScanHandler', null);
            processor = null;
        }
        if (__ANDROID__) {
            Application.android.off(Application.android.activityBackPressedEvent, onAndroidBackButton);
        }
        Application.off(Application.backgroundEvent, onBackground);
        Application.off(Application.foregroundEvent, onForeground);
    });

    let isVisible = false;
    function onNavigatedTo() {
        DEV_LOG && console.log('Camera', 'onNavigatedTo');
        isVisible = true;
        powerSavingMode = false;
        setKeepScreenOn(true);
        (async () => {
            try {
                await startPreview();
                applyProcessor();
            } catch (error) {
                console.error(error, error.stack);
            }
            torchSuspended = false;
            resetIdleTimer();
        })();
    }
    function onNavigatedFrom() {
        DEV_LOG && console.log('Camera', 'onNavigatedFrom');
        isVisible = false;
        clearIdleTimer();
        setKeepScreenOn(false);
        torchSuspended = true;
        if (!startOnCam && document) {
            document.removeFromDisk();
            document = null;
        }
        stopPreview();
    }
    let previewStarted = false;
    async function startPreview() {
        try {
            DEV_LOG && console.log('[Camera]', 'startPreview', !!cameraView);
            if (!previewStarted) {
                await requestCameraPermission();
                previewStarted = true;
                if (cameraView?.nativeView) {
                    cameraView.nativeView.readyToStartPreview = true;
                    cameraView.nativeView.startPreview();
                }
                setAutoScanEnabled(true);
            }
        } catch (error) {
            showError(error);
        }
    }
    function stopPreview(force = false) {
        DEV_LOG && console.log('stopPreview', force, previewStarted, takingPicture);
        if (force || previewStarted) {
            previewStarted = false;
            setAutoScanEnabled(false);
            cameraView?.nativeView.stopPreview();
            if (cropView?.nativeView) {
                cropView.nativeView.quads = null;
            }
        }
    }

    function onBackground() {
        DEV_LOG && console.log('[Camera]', 'onBackground', !!cameraView);
        clearIdleTimer();
        setKeepScreenOn(false);
        stopPreview();
    }
    function onForeground() {
        DEV_LOG && console.log('[Camera]', 'onForeground', !!cameraView);
        if (isVisible && !powerSavingMode) {
            setKeepScreenOn(true);
            startPreview();
            resetIdleTimer();
        }
    }
    let saveCalled = false;
    export let saveCurrentDocument = async () => {
        if (saveCalled) {
            return;
        }
        saveCalled = true;
        let theDocument = document;
        const newDocument = !theDocument;
        try {
            DEV_LOG && console.log('saveCurrentDocument', newDocument, !!theDocument);
            const addedCount = Math.max(1, pagesToAdd.length);
            if (!theDocument) {
                theDocument = document = await OCRDocument.createDocument(pagesToAdd, folder);
                DEV_LOG && console.log('saveCurrentDocument document created', newDocument, !!theDocument);
                if (autoSaveGallery && theDocument?.pages?.length) {
                    const newlyAdded = theDocument.pages.slice(-addedCount).map((p) => ({ page: p, document: theDocument }));
                    await quickSaveImagesToDefault(newlyAdded).catch(showError);
                }
                if (startOnCam) {
                    await goToDocumentAfterScan(theDocument);
                }
            } else {
                await theDocument.addPages(pagesToAdd);
                await theDocument.save({}, false);
                if (autoSaveGallery && theDocument?.pages?.length) {
                    const newlyAdded = theDocument.pages.slice(-addedCount).map((p) => ({ page: p, document: theDocument }));
                    await quickSaveImagesToDefault(newlyAdded).catch(showError);
                }
            }
            DEV_LOG && console.log('saveCurrentDocument done ', startOnCam, newDocument, !!theDocument);
            if (theDocument) {
                if (!startOnCam) {
                    DEV_LOG && console.log('closing cameral modal ', !!theDocument);
                    closeModal(theDocument);
                } else {
                    pagesToAdd = [];
                    document = null;
                    saveCalled = false;
                }
            }
        } catch (error) {
            showError(error);
        }
    };

    function onGoBack() {
        if (PRODUCTION && pagesToAdd.length > 0) {
            confirmGoBack({ message: lc('sure_cancel_import'), onGoBack: closeModal });
        } else {
            if (onClose) {
                onClose();
            } else {
                closeModal(undefined);
            }
        }
    }

    const onAndroidBackButton = (data: AndroidActivityBackPressedEventData) =>
        onBackButton(page?.nativeView, () => {
            if (powerSavingMode) {
                data.cancel = true;
                exitPowerSaving();
                return;
            }
            if (!startOnCam && takingPicture) {
                data.cancel = true;
            } else if (pagesToAdd.length > 0) {
                data.cancel = true;
                onGoBack();
            }
        });

    export let pagesToAdd: PageData[] = [];

    $: nbPages = pagesToAdd.length;
    $: lastPage = pagesToAdd[nbPages - 1];
    function animateFocusRing(x: number, y: number) {
        const view = focusRing?.nativeView;
        view._batchUpdate(() => {
            view.left = x - 35;
            view.top = y - 35;
            view.opacity = 1;
            view.scaleX = 1;
            view.scaleY = 1;
        });
        view.animate({
            delay: 500,
            duration: 300,
            opacity: 0,
            scale: {
                x: 0.7,
                y: 0.7
            }
        });
    }
    function focusCamera(e) {
        resetIdleTimer();
        try {
            const x = e.getX();
            const y = e.getY();
            DEV_LOG && console.log('focusCamera', x, y);
            animateFocusRing(x, y);
            const view = cameraView.nativeView;
            view.focusAtPoint(x, y);
        } catch (error) {
            showError(error);
        }
    }
    const onZoom = debounce(
        function onZoom(event) {
            resetIdleTimer();
            zoom = clampZoom(event.zoom, minZoom, maxZoom, neutralZoom);
            ApplicationSettings.setNumber('defaultZoom', zoom);
            floatZoom = zoom;
        },
        500,
        { leading: true }
    );
    const setZoomThrottled = debounce(
        function (value) {
            zoom = value;
            ApplicationSettings.setNumber('defaultZoom', zoom);
        },
        500,
        { leading: true }
    );
    let floatZoom = zoom;
    const ZOOM_THUMB_STEPS = 1000;
    $: zoomThumbStars = Math.round((zoomToPercent(floatZoom, minZoom, maxZoom) / ZOOM_SLIDER_STEPS) * ZOOM_THUMB_STEPS);

    // 計算滑動條上的三個鏡頭切換點位置
    $: lensPoints = (() => {
        if (!(maxZoom > minZoom)) return [];
        const points: { value: number; label: string; star: number }[] = [];
        const addPoint = (val: number) => {
            const clamped = clampZoom(val, minZoom, maxZoom, neutralZoom);
            if (points.some((p) => Math.abs(p.value - clamped) < 0.12)) return;
            const pct = zoomToPercent(clamped, minZoom, maxZoom);
            const star = Math.max(1, Math.min(999, Math.round((pct / ZOOM_SLIDER_STEPS) * 1000)));
            const rounded = Math.round(clamped * 10) / 10;
            const label = Math.abs(rounded - Math.round(rounded)) < 0.05 ? `${Math.round(rounded)}x` : `${rounded}x`;
            points.push({ value: clamped, label, star });
        };
        addPoint(minZoom < 0.9 ? minZoom : neutralZoom);
        if (minZoom < 0.9) {
            addPoint(neutralZoom);
        } else if (maxZoom >= 2.0) {
            addPoint(2.0);
        }
        if (maxZoom >= 2.8) {
            addPoint(3.0);
        } else if (maxZoom >= 1.5) {
            addPoint(Math.round(maxZoom * 10) / 10);
        }
        return points;
    })();

    function jumpToZoom(target: number) {
        resetIdleTimer();
        const clamped = clampZoom(target, minZoom, maxZoom, neutralZoom);
        zoom = clamped;
        floatZoom = clamped;
        ApplicationSettings.setNumber('defaultZoom', zoom);
    }

    function onZoomValue(e) {
        resetIdleTimer();
        const value = percentToZoom(e.value, minZoom, maxZoom, neutralZoom);
        if (Math.abs(value - zoom) < 1e-3) {
            return;
        }
        floatZoom = value;
        setZoomThrottled(value);
    }

    let autoScan = ApplicationSettings.getBoolean('autoScan', AUTO_SCAN_ENABLED);
    let processor;
    let autoScanHandler;
    function applyAutoScan(value: boolean) {
        const nCropView = cropView?.nativeView;
        if (!cropEnabled || !nCropView) {
            return;
        }
        if (value) {
            const newAutoScanHandler = createAutoScanHandler(nCropView, (result) => {
                DEV_LOG && console.log('onAutoScan', result);
                if (!saveCalled && !powerSavingMode && cameraOpened && previewStarted && cameraView?.nativeView && autoScanHandler && autoScanHandler.enabled) {
                    takePicture(true);
                }
            });
            setNativeProperty(newAutoScanHandler, 'distanceThreshod', ApplicationSettings.getNumber('autoScan_distanceThreshold', AUTO_SCAN_DISTANCETHRESHOLD));
            setNativeProperty(newAutoScanHandler, 'autoScanDuration', ApplicationSettings.getNumber('autoScan_autoScanDuration', AUTO_SCAN_DURATION));
            setNativeProperty(newAutoScanHandler, 'preAutoScanDelay', ApplicationSettings.getNumber('autoScan_preAutoScanDelay', AUTO_SCAN_DELAY));
            autoScanHandler = newAutoScanHandler;
            if (processor) {
                setNativeProperty(processor, 'autoScanHandler', autoScanHandler);
            }
        } else {
            if (processor) {
                setNativeProperty(processor, 'autoScanHandler', null);
            }
            autoScanHandler = null;
        }
    }
    function toggleAutoScan(apply = true) {
        resetIdleTimer();
        if (!cropEnabled) {
            return;
        }
        DEV_LOG && console.log('toggleAutoScan', autoScan, apply);
        autoScan = !autoScan;
        ApplicationSettings.setBoolean('autoScan', autoScan);
        if (apply) {
            applyAutoScan(autoScan);
        }
    }
    async function applyProcessor() {
        try {
            const nCropView = cropView?.nativeView?.nativeViewProtected;
            const nCameraView = cameraView?.nativeView;
            DEV_LOG && console.log('applyProcessor', processor, cropEnabled, nCropView, nCameraView, isVisible);
            if (processor || !cropEnabled || !isVisible || !nCameraView || !nCropView) {
                return;
            }
            if (!QRCodeOnly) {
                const showAutoScanWarning = ApplicationSettings.getBoolean('showAutoScanWarning', true);
                if (showAutoScanWarning) {
                    if (autoScan) {
                        const result = await confirm({
                            message: lc('auto_scan_first_use'),
                            okButtonText: lc('enable'),
                            cancelButtonText: lc('disable')
                        });
                        if (!result && autoScan) {
                            toggleAutoScan(false);
                        }
                    }
                    ApplicationSettings.setBoolean('showAutoScanWarning', false);
                }
            }
            const qrCodeCallback = createQRCodeCallback(QRCodeOnly ? (str) => closeModal(JSON.parse(str)) : null);
            if (__ANDROID__) {
                const context = Utils.android.getApplicationContext();
                processor = new com.akylas.documentscanner.CustomImageAnalysisCallback(context, nCropView, qrCodeCallback);
                (processor as com.akylas.documentscanner.CustomImageAnalysisCallback).setDetectQRCode(QRCodeOnly);
                (processor as com.akylas.documentscanner.CustomImageAnalysisCallback).setDetectDocuments(!QRCodeOnly);
                nCameraView.processor = processor;
            } else {
                processor = OpencvDocumentProcessDelegate.alloc().initWithCropViewOnQRCode(nCropView, qrCodeCallback);
                nCameraView.processor = processor;
                (processor as OpencvDocumentProcessDelegate).detectQRCode = QRCodeOnly;
                (processor as OpencvDocumentProcessDelegate).detectDocuments = !QRCodeOnly;
            }
            DEV_LOG && console.log('applyProcessor', processor, previewResizeThreshold);
            applyAutoScan(autoScan);
            setNativeProperty(processor, 'previewResizeThreshold', previewResizeThreshold);

            if (documentsService.started) {
                await startPreview();
            } else {
                documentsService.once('started', startPreview);
            }
        } catch (error) {
            showError(error);
        }
    }

    const overlayButtonVariant = __IOS__ ? 'clearGlass' : 'text';
    const activeButtonVariant = __IOS__ ? 'prominentGlass' : 'contained';
    const FLASH_ICON_IDS = ['flash_off', 'flash_on', 'flash_auto'];

    let batchMessage: string = null;
    let batchMessageTimeout: ReturnType<typeof setTimeout>;
    function toggleBatchMode() {
        resetIdleTimer();
        batchMode = !batchMode;
        batchMessage = `${lc('batch_mode')}: ${batchMode ? lc('on') : lc('off')}`;
        clearTimeout(batchMessageTimeout);
        batchMessageTimeout = setTimeout(() => (batchMessage = null), 1500);
    }

    function showFlashMenu(event: EventData) {
        resetIdleTimer();
        const flashTitles = [lc('off'), lc('on'), lc('auto')];
        showMenu({
            anchor: event.object instanceof View ? event.object : null,
            items: [
                ...FLASH_ICON_IDS.map((iconId, index) => ({ title: flashTitles[index], icon: appIcon(iconId), checked: flashMode === index, onSelect: () => (flashMode = index) })),
                { separator: true },
                { title: lc('torch'), icon: appIcon('torch'), checked: torchEnabled, onSelect: switchTorch }
            ]
        });
    }

    function showMoreMenu(event: EventData) {
        resetIdleTimer();
        showMenu({
            anchor: event.object instanceof View ? event.object : null,
            items: [
                { title: lc('camera_settings'), icon: appIcon('tune'), disabled: __ANDROID__ && !cameraOpened, onSelect: showCameraSettings },
                { separator: true },
                { title: CARD_APP ? lc('cards') : lc('documents'), icon: appIcon('folder'), onSelect: showDocumentsList },
                { title: lc('preferences'), icon: appIcon('settings'), onSelect: () => showSettings() }
            ]
        });
    }

    const borderStroke = 3;
    const borderPaint = new Paint();
    borderPaint.strokeWidth = borderStroke;
    borderPaint.style = Style.STROKE;
    borderPaint.color = 'white';

    function onAutoScanChanged(value) {
        if (takPictureBtnCanvas?.nativeView) {
            takPictureBtnCanvas.nativeView.invalidate();
        }
    }
    $: onAutoScanChanged(autoScan);
    function drawTakePictureBtnBorder({ canvas }: { canvas: Canvas }) {
        const w = canvas.getWidth();
        const h = canvas.getHeight();
        const radius = Math.min(w, h) / 2 - borderStroke / 2;
        if (autoScan) {
            canvas.drawArc(w / 2 - radius, h / 2 - radius, w / 2 + radius, h / 2 + radius, 0, 270, false, borderPaint);
        } else {
            canvas.drawCircle(w / 2, h / 2, radius, borderPaint);
        }
    }

    let maxZoom = 1;
    let minZoom = 1;
    let neutralZoom = 1;
    let cameraOpened = false;
    function onCameraOpen({ object }: { object: CameraView }) {
        try {
            minZoom = cameraView.nativeView.minZoom;
            maxZoom = Math.min(cameraView.nativeView.maxZoom, 16);
            if (!PRODUCTION && maxZoom === minZoom) {
                maxZoom = minZoom * 8;
            }
            neutralZoom = clampZoom(cameraView.nativeView.neutralZoom, minZoom, maxZoom, minZoom);
            zoom = clampZoom(ApplicationSettings.getNumber('defaultZoom', neutralZoom), minZoom, maxZoom, neutralZoom);
            floatZoom = zoom;
            DEV_LOG && console.log('onCameraOpen', minZoom, maxZoom, zoom);
            if (__ANDROID__) {
                const allSizes = cameraView.nativeView.getAllAvailablePictureSizes() || [];
                const pickHighest43 = (sizes: { pictureSize: string; aspectRatio: string }[]) => {
                    if (!sizes.length) return null;
                    const parsePixels = (ps: string) => {
                        const parts = ps?.split('x').map(Number);
                        return parts?.length === 2 && !isNaN(parts[0]) && !isNaN(parts[1]) ? { w: parts[0], h: parts[1], px: parts[0] * parts[1] } : { w: 0, h: 0, px: 0 };
                    };
                    const fourThree = sizes.filter((s) => {
                        if (s.aspectRatio === '4:3') return true;
                        const { w, h } = parsePixels(s.pictureSize);
                        return h > 0 && Math.abs(w / h - 4 / 3) < 0.05;
                    });
                    const pool = fourThree.length ? fourThree : sizes;
                    return pool.reduce((best, cur) => (parsePixels(cur.pictureSize).px > parsePixels(best.pictureSize).px ? cur : best), pool[0]);
                };
                const resolution = ApplicationSettings.getBoolean(SETTINGS_CAMERA_USER_DEFINED_RESOLUTION, false)
                    ? cameraView.nativeView.getCurrentResolutionInfo()
                    : pickHighest43(allSizes);
                if (resolution) {
                    cameraOptionsStore.update((state) => {
                        state['aspectRatio'] = resolution.aspectRatio;
                        state['pictureSize'] = resolution.pictureSize;
                        return state;
                    });
                }
            }
            cameraOpened = true;
            resetIdleTimer();
        } catch (error) {
            showError(error);
        }
    }
    function onCameraHolderLoaded() {
        DEV_LOG && console.log('Camera', 'onCameraHolderLoaded');
        if (__IOS__) {
            cameraView.nativeView.nativeViewProtected.automaticallyUpdatesDeviceOrientation = false;
        }
        applyProcessor();
    }
</script>

<page bind:this={page} id="camera" actionBarHidden={true} screenOrientation="portrait" statusBarStyle="dark" on:navigatedTo={onNavigatedTo} on:navigatedFrom={onNavigatedFrom}>
    <gridlayout class="pageContent" backgroundColor="black" rows="auto,*,auto" on:touch={onCameraActivity}>
        <absolutelayout rowSpan={viewsize === 'full' ? 3 : 2} on:loaded={onCameraHolderLoaded}>
            <cameraView
                bind:this={cameraView}
                {aspectRatio}
                autoFocus={true}
                captureMode={1}
                enablePinchZoom={true}
                flashMode={actualFlashMode}
                {frontMirrored}
                height="100%"
                jpegQuality={compressQuality}
                {pictureSize}
                readyToStartPreview={false}
                ios:iosCaptureMode="videoWithoutAudio"
                {stretch}
                width="100%"
                {zoom}
                on:cameraOpen={onCameraOpen}
                on:zoom={onZoom}
                on:tap={focusCamera} />
            <cropview bind:this={cropView} colors={[colorPrimary]} fillAlpha={120} height="100%" isUserInteractionEnabled={false} {stretch} strokeWidth={3} width="100%" />
            <absolutelayout bind:this={focusRing} borderColor="white" borderRadius={35} borderWidth={1.5} height={70} opacity={0} width={70} />
        </absolutelayout>

        <gridlayout columns="auto,*,auto" marginLeft={12} marginRight={12} marginTop={8} android:marginTop={8 + $windowInset.top}>
            {#if !startOnCam}
                <uibutton
                    class="overlayIconButton"
                    accessibilityLabel={lc('close')}
                    color="white"
                    height={44}
                    variant={overlayButtonVariant}
                    width={44}
                    {...{ src: appIcon('close') }}
                    on:tap={() => onGoBack()}
                    use:counterRotate />
            {/if}
            <stacklayout col={2} orientation="horizontal">
                <uibutton
                    class="overlayIconButton"
                    accessibilityLabel="自動存圖"
                    color="white"
                    height={44}
                    margin={4}
                    variant={autoSaveGallery ? activeButtonVariant : overlayButtonVariant}
                    width={44}
                    {...{ src: appIcon('save_gallery') }}
                    on:tap={toggleAutoSaveGallery}
                    use:counterRotate />
                <uibutton
                    class="overlayIconButton"
                    accessibilityLabel={lc('flash_mode')}
                    color="white"
                    height={44}
                    margin={4}
                    variant={torchEnabled ? activeButtonVariant : overlayButtonVariant}
                    width={44}
                    {...{ src: appIcon(torchEnabled ? 'torch' : (FLASH_ICON_IDS[flashMode] ?? 'flash_off')) }}
                    on:tap={showFlashMenu}
                    use:counterRotate />
                <uibutton
                    class="overlayIconButton"
                    accessibilityLabel={lc('toggle_camera')}
                    color="white"
                    height={44}
                    margin={4}
                    variant={overlayButtonVariant}
                    width={44}
                    {...{ src: appIcon('switch_camera') }}
                    on:tap={toggleCamera}
                    use:counterRotate />
                <uibutton
                    class="overlayIconButton"
                    accessibilityLabel={startOnCam ? lc('more_options') : lc('camera_settings')}
                    color="white"
                    height={44}
                    isEnabled={startOnCam || cameraOpened}
                    margin={4}
                    variant={overlayButtonVariant}
                    width={44}
                    {...{ src: appIcon(startOnCam ? (__IOS__ ? 'more' : 'settings') : 'tune') }}
                    on:tap={startOnCam ? showMoreMenu : showCameraSettings}
                    use:counterRotate />
            </stacklayout>
        </gridlayout>

        <!-- 變焦滑動條 + 軌道上的三顆鏡頭切換點 -->
        <gridlayout
            horizontalAlignment="center"
            marginBottom={5}
            row={1}
            rows="auto,auto"
            verticalAlignment="bottom"
            visibility={(maxZoom !== 1 || minZoom !== 1) && maxZoom !== minZoom ? 'visible' : 'collapsed'}
            width="76%">
            <gridlayout columns="{zoomThumbStars}*,40,{ZOOM_THUMB_STEPS - zoomThumbStars}*" row={0}>
                <slider
                    colSpan={3}
                    maxValue={ZOOM_SLIDER_STEPS}
                    minValue={0}
                    thumbColor="transparent"
                    trackBackgroundColor={colorBackground}
                    value={zoomToPercent(zoom, minZoom, maxZoom)}
                    on:valueChange={onZoomValue} />
                {#each lensPoints as lp (lp.label)}
                    <gridlayout colSpan={3} columns="{lp.star}*,10,{1000 - lp.star}*" isUserInteractionEnabled={false} marginLeft={14} marginRight={14} verticalAlignment="center">
                        <label
                            backgroundColor={Math.abs(floatZoom - lp.value) < 0.15 ? colorPrimary : 'white'}
                            borderColor="#88000000"
                            borderRadius={5}
                            borderWidth={1}
                            col={1}
                            height={10}
                            width={10} />
                    </gridlayout>
                {/each}
                <label
                    backgroundColor={colorBackground}
                    borderColor={colorOutlineVariant}
                    borderRadius={20}
                    borderWidth={1}
                    col={1}
                    color={colorOnBackground}
                    fontSize={13}
                    height={40}
                    isUserInteractionEnabled={false}
                    text={Math.round(floatZoom * 10) / 10 + 'x'}
                    textAlignment="center"
                    verticalTextAlignment="center"
                    width={40}
                    use:counterRotate />
            </gridlayout>
            <gridlayout marginLeft={8} marginRight={8} marginTop={2} row={1}>
                {#each lensPoints as lp (lp.label)}
                    <gridlayout columns="{lp.star}*,auto,{1000 - lp.star}*">
                        <label
                            backgroundColor={Math.abs(floatZoom - lp.value) < 0.15 ? colorPrimary : '#99000000'}
                            borderRadius={10}
                            col={1}
                            color="white"
                            fontSize={11}
                            fontWeight="bold"
                            padding="2 7"
                            text={lp.label}
                            textAlignment="center"
                            on:tap={() => jumpToZoom(lp.value)}
                            use:counterRotate />
                    </gridlayout>
                {/each}
            </gridlayout>
        </gridlayout>

        <label
            backgroundColor="#99000000"
            borderRadius={16}
            color="white"
            fontSize={14}
            horizontalAlignment="center"
            isUserInteractionEnabled={false}
            marginBottom={72}
            padding="6 14"
            row={1}
            text={batchMessage}
            verticalAlignment="bottom"
            visibility={batchMessage ? 'visible' : 'collapsed'}
            use:counterRotate />

        <gridlayout columns="*,auto,*" ios:paddingBottom={30} android:marginBottom={30 + $windowInset.bottom} paddingTop={10} row={2} visibility={QRCodeOnly ? 'collapsed' : 'visible'}>
            <stacklayout horizontalAlignment="left" marginLeft={16} orientation="horizontal" verticalAlignment="center">
                {#if !onlyForOCR}
                    <uibutton
                        class="overlayIconButton"
                        accessibilityLabel={lc('batch_mode')}
                        color="white"
                        height={44}
                        margin={4}
                        variant={batchMode ? activeButtonVariant : overlayButtonVariant}
                        width={44}
                        {...{ src: appIcon(batchMode ? 'batch' : 'image') }}
                        on:tap={toggleBatchMode}
                        use:counterRotate />
                {/if}
                <gridlayout height={48} margin={4} visibility={lastPage?.imagePath ? 'visible' : 'collapsed'} width={48} use:counterRotate>
                    <image
                        borderColor="white"
                        borderRadius={8}
                        borderWidth={1.5}
                        ios:contextOptions={IMAGE_CONTEXT_OPTIONS}
                        decodeWidth={Utils.layout.toDevicePixels(48)}
                        imageRotation={lastPage?.rotation ?? 0}
                        src={lastPage?.imagePath}
                        stretch="aspectFill" />
                    <label
                        backgroundColor={colorPrimary}
                        borderRadius={9}
                        color="white"
                        fontSize={11}
                        height={18}
                        horizontalAlignment="right"
                        isUserInteractionEnabled={false}
                        text={nbPages + ''}
                        textAlignment="center"
                        verticalAlignment="top"
                        visibility={nbPages ? 'visible' : 'hidden'}
                        width={18} />
                </gridlayout>
            </stacklayout>

            <gridlayout col={1} height={70} horizontalAlignment="center" opacity={takingPicture ? 0.6 : 1} verticalAlignment="center" width={70}>
                <canvasView bind:this={takPictureBtnCanvas} class:infinite-rotate={autoScan} on:draw={drawTakePictureBtnBorder}> </canvasView>
                <gridlayout
                    backgroundColor="white"
                    borderRadius={27}
                    height={54}
                    horizontalAlignment="center"
                    rippleColor="black"
                    width={54}
                    on:tap={() => takePicture()}
                    on:longPress={() => toggleAutoScan()} />
            </gridlayout>

            <uibutton
                class="overlayIconButton"
                accessibilityLabel={lc('finish')}
                col={2}
                color="white"
                height={56}
                horizontalAlignment="right"
                marginRight={16}
                variant="prominentGlass"
                verticalAlignment="center"
                visibility={nbPages > 0 ? 'visible' : 'hidden'}
                width={56}
                {...{ src: appIcon('check') }}
                on:tap={() => saveCurrentDocument()}
                use:counterRotate />
        </gridlayout>

        <!-- 久未操作純黑省電遮罩（上滑解鎖） -->
        <gridlayout
            backgroundColor="#000000"
            rowSpan={3}
            visibility={powerSavingMode ? 'visible' : 'collapsed'}
            on:touch={onPowerOverlayTouch}>
            <stacklayout horizontalAlignment="center" isUserInteractionEnabled={false} verticalAlignment="center">
                <label color="#666666" fontSize={36} horizontalAlignment="center" text="▲" />
                <label color="#888888" fontSize={18} fontWeight="bold" horizontalAlignment="center" marginTop={12} text="螢幕省電模式中" />
                <label color="#666666" fontSize={14} horizontalAlignment="center" marginTop={6} text="向上滑動螢幕解鎖繼續掃描" />
            </stacklayout>
        </gridlayout>
    </gridlayout>
</page>
