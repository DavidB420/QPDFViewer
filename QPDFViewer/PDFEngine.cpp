/**
 * Copyright 2026 David Badiei
 *
 * This file is part of QPDFViewer, hereafter referred to as the program.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#include "PDFEngine.h"

#include <qimage.h>
#include <qlabel.h>
#include <qwidget.h>
#include <qpainter.h>
#include <qtreeview.h>
#include <qstandarditemmodel.h>
#include <string>
#include <qmessagebox.h>
#include <poppler-qt5.h>
#include <qthread.h>
#include <qfileinfo.h>
#include "Page.h"
#include "Viewer.h"
#include "TextBoxDialog.h"
#include "NavigationBar.h"
#include "HyperlinkObject.h"
#include "PasswordBoxDialog.h"
#include "FindAllWorker.h"
#include "PageRendererWorker.h"
#include <qregularexpression.h>

PDFEngine::PDFEngine(std::string fileName, QWidget *parentWindow)
{
	//Save parent window from viewer
	this->parentWindow = parentWindow;
	
	//Before loading document, set success to true
	success = true;
	password = "";
	hasPassword = false;

	//Load pdf doc
	this->fileName = fileName;

	doc = NULL;
	currentFindAllWorker = NULL;
	currentFindAllThread = NULL;

	int refreshResult = refreshEngine();
	if (refreshResult < 1) {
		if (refreshResult > -1) QMessageBox::critical(parentWindow,"Error loading document", "Failed to load: " + QString::fromStdString(fileName));
		success = false;
		return;
	}
	
	//Unlock document if necessary
	unlockDocument();

	//Initialize variables to defaults
	outputLabel = NULL;

	currentPage = 1;
	scaleValue = 100;

	pdfRotation = Poppler::Page::Rotate0;

	documentHeight = 0;

	foundPageNum = -1;

	searchPos = 0;

	rerender = false;

	useMultithreading = false;

	qRegisterMetaType<SearchResult>("SearchResult");
	qRegisterMetaType<Poppler::Page::Rotation>("Poppler::Page::Rotation");

	cacheSize = 200;
	multithreadTime = 400;
	cacheTime = 800;
}

PDFEngine::~PDFEngine()
{
	emit findAllBoxMsg("Interrupted");
	cancelFindAllWorker();
	
	QList<int> keys = renderThreadList.keys();
	for (int i = 0; i < keys.length(); i++)
		killThread(renderThreadList[keys.at(i)]);

	delete doc;
}

QImage PDFEngine::returnImage(QString fileName, QString password, bool hasPassword, int pageNum, int scaleValue, Poppler::Page::Rotation pdfRotation, Poppler::Document* document, Poppler::Document* (*check1)(void*), Poppler::Document* (*check2)(void*), void* ctx)
{
	Poppler::Document* doc = document != NULL ? document : Poppler::Document::load(fileName);
	bool ownsDoc = (document == NULL);

	if (doc == NULL)
		return QImage();

	if (hasPassword)
		doc->unlock(password.toLatin1(), password.toLatin1());

	doc->setRenderHint(Poppler::Document::Antialiasing, true);
	doc->setRenderHint(Poppler::Document::TextAntialiasing, true);

	//Create poppler image based on current page, rotation and scale values
	Poppler::Page* page = doc->page(pageNum-1);

	//Reload if page is unavailable
	if (check1 != NULL && page == NULL) {
		if (ownsDoc) delete doc; //only delete if we own, prevents leak when multithreading with no doc specified
		doc = check1(ctx);
		ownsDoc = false;
		if (doc == NULL)	return QImage();
		page = doc->page(pageNum - 1);
	}

	if (!page) {
		if (ownsDoc) delete doc;
		return QImage();
	}

	//Convert the poppler into QImage
	QImage image = page->renderToImage((float)72 * scaleValue / 75, (float)72 * scaleValue / 75,-1, -1, -1, -1, pdfRotation);

	//Reload page if image is null
	if (check2 != NULL && image.isNull()) {
		delete page;
		if (ownsDoc) delete doc;
		doc = check2(ctx);
		ownsDoc = false;
		if (doc == NULL)	return QImage();
		page = doc->page(pageNum - 1);
		image = page->renderToImage((float)72 * scaleValue / 75, (float)72 * scaleValue / 75,-1, -1, -1, -1, pdfRotation);
	}

	//Delete poppler page
	delete page;
	if (ownsDoc) delete doc;

	return image;
}

Page* PDFEngine::returnDefaultImage(int h)
{
	//Load prexisting page if it exists and matches same requirements, otherwise return loading icon
	QImage img(":/images/assets/loadingIcon.png");
	
	for (int i = 0; i < previousPages.length(); i++) {
		if (!rerender && previousPages.at(i)->getPageNumber() == getCurrentPage() && previousPages.at(i)->getParent() == this && previousPages.at(i)->getScale() == scaleValue && previousPages.at(i)->getRotation() == pdfRotation)
			img = previousPages.at(i)->getPagePixmap().toImage();
	}
	
	Page* loadingPage = new Page(this->parentWindow, this, &img);
	loadingPage->setFixedSize(img.width(), h);

	return loadingPage;
}

QString PDFEngine::getPassword() { 	return password; }

bool PDFEngine::getHasPassword() { return hasPassword; }

int PDFEngine::getTotalNumberOfPages() { return doc->numPages(); }

int PDFEngine::getCurrentPage() { return currentPage; }

int PDFEngine::getScaleValue() { return scaleValue; }

bool PDFEngine::setCurrentPage(int page)
{
	if (page <= 0 || page > getTotalNumberOfPages())	return false;

	currentPage = page;

	return true;
}

bool PDFEngine::setCurrentScale(int scale)
{
	if (scale <= 0)	return false;

	scaleValue = scale;

	return true;
}

bool PDFEngine::findPhraseInDocument(std::string phrase, Poppler::Page::SearchDirection direction)
{
	//Start with defaults
	int currentSearch = currentPage;
	bool result = false;
	selectedRect.clear();

	while (currentSearch >= 1 && currentSearch <= getTotalNumberOfPages()) {
		Poppler::Page* page = doc->page(currentSearch - 1);

		//If its a new page reset the page rect, otherwise do not so the search picks more than just the first item on the page
		if (currentPage != currentSearch)
			foundRect.clear();

		//If we are searching backwards and are on a new page we have search all the way forward on that page to search backwards
		if (direction == Poppler::Page::SearchDirection::PreviousResult && currentPage != currentSearch) {
			result = true;
			int iter = 0;
			while (result) {
				result = documentSearch(page, currentSearch, phrase, &foundRect, Poppler::Page::NextResult, pdfRotation);
				iter++;
			}
			//If there is one result on the page, just say we found a result
			if (iter == 2)
				result = true;
		}
		
		//If result is still false, try to do a search in the right direction
		if (!result)
			result = documentSearch(page, currentSearch, phrase, &foundRect, direction, pdfRotation);

		//If a result has been found, select it, then break out of the loop
		if (result) {
			selectedRect.append(foundRect);
			currentPage = currentSearch;
			foundPageNum = currentSearch;
			currentSearch = -1;
		}

		//Bidirectionally update page if nothing was found on the current page
		if (direction == Poppler::Page::SearchDirection::NextResult)
			currentSearch++;
		else if (direction == Poppler::Page::SearchDirection::PreviousResult)
			currentSearch--;

		//Delete poppler page when done
		delete page;
	}

	return result;
}

void PDFEngine::displayTextBox(QRectF dim)
{
	//Grab text from selection then display it in a dialog
	Poppler::Page* page = doc->page(currentPage - 1);

	double rectX = dim.x(), rectY = dim.y(), rectWidth = dim.width(), rectHeight = dim.height();
	
	//Check if selected text rectangle has a negative width or height, if so make it positive and update X and Y accordingly
	if (rectWidth < 0) {
		rectWidth = -rectWidth;
		rectX = rectX - rectWidth;
	}

	if (rectHeight < 0) {
		rectHeight = -rectHeight;
		rectY = rectY - rectHeight;
	}

	QRectF grabRect;

	QRectF pt(0.0, 0.0, page->pageSizeF().width(), page->pageSizeF().height());

	double x = rectX / scaleValue * 75;
	double y = rectY / scaleValue * 75;
	double width = rectWidth / scaleValue * 75;
	double height = rectHeight / scaleValue * 75;

	//Transform rectangle back to original unrotated version
	switch (pdfRotation) {
	case 1:
		grabRect = QRectF(y, pt.height() - x - width, height, width);
		break;
	case 2:
		grabRect = QRectF(pt.width() - x - width, pt.height() - y - height, width, height);
		break;
	case 3:
		grabRect = QRectF(pt.width() - y - height, x, height, width);
		break;
	case 0:
	default:
		grabRect = QRectF(x, y, width, height);
		break;
	}

	std::string foundText = page->text(grabRect).toStdString();
	delete page;
	TextBoxDialog* dialog = new TextBoxDialog(this->parentWindow, unwrappedCopy, &foundText);
	dialog->setAttribute(Qt::WA_DeleteOnClose);
	dialog->show();
}

void PDFEngine::displayAllText()
{
	//Display entire text contents of a page
	Poppler::Page* page = doc->page(getCurrentPage() - 1);
	QRectF rect(0, 0, ((pdfRotation == Poppler::Page::Rotate0 || pdfRotation == Poppler::Page::Rotate180) ? page->pageSizeF().width() : page->pageSizeF().height()) * (72.0 * scaleValue / 75.0) / 72.0, ((pdfRotation == Poppler::Page::Rotate0 || pdfRotation == Poppler::Page::Rotate180) ? page->pageSizeF().height() : page->pageSizeF().width()) * (72.0 * scaleValue / 75.0) / 72.0);
	delete page;
	displayTextBox(rect);
}

void PDFEngine::addNavOutline(NavigationBar* navBar)
{
	//Add toc to navigation bar if it exists
	try{
		QVector<Poppler::OutlineItem> outline = doc->outline();

		if (!outline.isEmpty()) {
			QStandardItemModel* model = new QStandardItemModel;

			QStandardItem* rootItem = model->invisibleRootItem();

			recursivelyFillModel(outline, rootItem, navBar);

			navBar->returnTree()->setModel(model);
		}
	} catch (const std::invalid_argument&) { return; }
}

void PDFEngine::rotatePDF(bool plus90)
{
	//Do either 90 CW or 90 CCW rotation, then update rotation value
	int x = pdfRotation;

	if (plus90) {
		x++;
		if (x == 4)
			x = 0;
	}
	else {
		x--;
		if (x == -1)
			x = 3;
	}

	switch (x) {
	case 0:
		pdfRotation = Poppler::Page::Rotate0;
		break;
	case 1:
		pdfRotation = Poppler::Page::Rotate90;
		break;
	case 2:
		pdfRotation = Poppler::Page::Rotate180;
		break;
	case 3:
		pdfRotation = Poppler::Page::Rotate270;
		break;
	}
}

unsigned long PDFEngine::getDocumentHeight()
{
	//Get total document height with spacing
	documentHeight = 0;
	
	updateHeightValues(true);
	
	return documentHeight;
}

QVector<Page*> PDFEngine::getVisiblePages()
{
	QVector <Page*> visiblePages;

	int maxHeight = parentWindow->height(); //Use max height as upper limit, after tha
	int i = 0; //stores current height of the pages
	int k = getCurrentPage(); //stores current page for restore later
	int j = k <= 3 ? 1 : k - 2; //Page counter, starts two pages before the current page
	int l = 0; //stores number of pages allowed after the max height limit
	int n = j;

	QSet<int> needed;
	for (int p = n; p <= getTotalNumberOfPages(); ++p) needed.insert(p);
	//Cancel any stale workers for pages no longer visible
	const QList<int> activeKeys = renderThreadList.keys();
	for (int key : activeKeys) {
		PageRendererWorker* w = renderThreadList[key].worker;
		bool outOfRange = !needed.contains(key);
		bool staleParams = (w->getScale() != this->getScaleValue()) || (w->getRotation() != static_cast<int>(this->getCurrentRotation()));
		if (outOfRange || staleParams) {
			killThread(renderThreadList[key]);
			renderThreadList.remove(key);
		}
	}

	//Run until offset limit is reached or we hit the end of the document
	while ((l <= 4) && j <= getTotalNumberOfPages()) {
		//Switch to page to be rendered
		setCurrentPage(j);

		//Only render page if necessary, otherwise keep existing page
		Page* page = NULL;
		for (int m = 0; m < previousPages.length(); m++) {
			if (!rerender && previousPages.at(m)->getPageNumber() == getCurrentPage() && previousPages.at(m)->getParent() == this && previousPages.at(m)->getScale() == scaleValue && previousPages.at(m)->getRotation() == pdfRotation &&
				previousPages.at(m)->getCurrentPoint().x() == 0 && previousPages.at(m)->getCurrentPoint().y() == 0 && previousPages.at(m)->getFirstPoint().x() == 0 && previousPages.at(m)->getFirstPoint().y() == 0 && foundPageNum != getCurrentPage())
				page = previousPages.at(m);
		}
		if (page == NULL) {
			//Use multithreading if taking too long
			if (useMultithreading) {
				if (!renderThreadList.keys().contains(this->getCurrentPage())) {
					Poppler::Page* probe = doc->page(this->getCurrentPage() - 1);
					if (probe == NULL)	reloadDocAndPage();
					else delete probe;

					//Grab page from cache if available
					if (pageCache.contains(getCurrentPage()) && pageCache[getCurrentPage()]->pdfRotation == this->getCurrentRotation() && pageCache[getCurrentPage()]->scaleValue == this->getScaleValue()) {
						page = new Page(this->parentWindow, this, &pageCache[getCurrentPage()]->image);
						addPageDecorations(page, this->getCurrentPage(), pageCache[getCurrentPage()]->image);
					}
					else {
						struct PageRenderTask renderTask;
						renderTask.fileName = QString::fromStdString(this->fileName);
						renderTask.scale = this->getScaleValue();
						renderTask.pageNum = this->getCurrentPage();
						renderTask.hasPassword = hasPassword;
						renderTask.password = password;
						renderTask.rotation = this->getCurrentRotation();
						renderTask.selectedRect = selectedRect;

						PageRendererWorker* worker = new PageRendererWorker(renderTask);
						QThread* thread = new QThread(this);
						struct PageRenderThread renderThreadStruct;
						renderThreadStruct.renderThread = thread;
						renderThreadStruct.worker = worker;
						renderThreadList[this->getCurrentPage()] = renderThreadStruct;
						worker->moveToThread(thread);
						connect(thread, &QThread::started, worker, &PageRendererWorker::run);
						connect(worker, &PageRendererWorker::finished, this, &PDFEngine::onPageRendered);
						connect(thread, &QThread::finished, worker, &QObject::deleteLater);

						thread->start();
						if (this->getCurrentPage() == k)
							thread->setPriority(QThread::HighestPriority);
						else
							thread->setPriority(QThread::HighPriority);
					}
				}
				//Display default loading image
				if (page == NULL)	page = returnDefaultImage(allPageHeights.at(this->getCurrentPage() - 1));
			}
			else {
				//Single threaded run, check elapsed time to see if multithreading is necessary
				QElapsedTimer timer;
				timer.start();
				QImage img = PDFEngine::returnImage(QString::fromStdString(fileName), password, hasPassword, currentPage, scaleValue, pdfRotation, doc, &PDFEngine::check1Static, &PDFEngine::check1Static, this);
				updateRenderTimeAvgs(timer.elapsed());
				if (img.isNull()) return QVector<Page*>{};
				page = new Page(this->parentWindow, this, &img);
				page->resize(img.width(), img.height());
				addPageDecorations(page, this->getCurrentPage(), img);
			}
		}
		if (page == NULL)
			return QVector<Page*>{};
		visiblePages.push_back(page);

		//Update current height and page counter
		i += page->height();
		j++;

		//If current height has exceeded max height, we have reached the offset pages
		if (i > maxHeight)
			l++;
	}

	//Restore current page
	setCurrentPage(k);

	//Save page list for next run
	previousPages = visiblePages;

	return visiblePages;
}

QVector<int> PDFEngine::getPageHeights()
{
	//Get the heights of all the pages
	allPageHeights.clear();

	updateHeightValues(false);
	
	return allPageHeights;
}

Poppler::Page::Rotation PDFEngine::getCurrentRotation()
{
	return pdfRotation;
}

bool PDFEngine::getSuccess()
{
	return success;
}

bool PDFEngine::getAllSearchResults(int direction, std::string phrase, int tabNum)
{
	//Kill all workers currently running
	cancelFindAllWorker();
	
	//Check if file is still available before running
	std::string foundFileName = checkFileAvailable(fileName);
	
	if (foundFileName != "") {
		//Create a find all worker with proper parameters and run in seperate thread
		currentFindAllWorker = new FindAllWorker(QString::fromStdString(foundFileName),  QString::fromStdString(phrase), password, hasPassword, getCurrentPage(), getTotalNumberOfPages(), direction, tabNum, getCurrentRotation());
		currentFindAllThread = new QThread(this);

		currentFindAllWorker->moveToThread(currentFindAllThread);

		//Set up all signals for running the worker, checking when a result is ready, and when the worker is finished
		connect(currentFindAllThread, &QThread::started, currentFindAllWorker, &FindAllWorker::run);
		connect(currentFindAllWorker, &FindAllWorker::finishedResult, this, &PDFEngine::findAllResult);
		connect(currentFindAllWorker, &FindAllWorker::finished, this, &PDFEngine::cancelFindAllWorkerGracefully);

		currentFindAllThread->start();
		return true;
	}
	else return false;
}

void PDFEngine::setRerender(bool rerender) { this->rerender = rerender;  }

void PDFEngine::updateParentWindow(QWidget* parent) 
{ 
	this->parentWindow = parent; 
}

int PDFEngine::refreshEngine()
{
	//Should return file name if available
	std::string tmp = checkFileAvailable(fileName);

	if (tmp == "")
		return -1;

	if (doc != NULL)
		delete doc;
	
	doc = Poppler::Document::load(QString::fromStdString(this->fileName));

	if (doc != NULL && hasPassword)
		doc->unlock(password.toLatin1(), password.toLatin1());

	return doc != NULL ? 1 : 0;
}

void PDFEngine::rerenderAllPages()
{
	rerender = true;
	pageCache.clear();
}

void PDFEngine::updateCustomValues(bool unwrappedCopy, int cacheSize, int multithreadTime, int cacheTime)
{
	this->unwrappedCopy = unwrappedCopy;
	this->cacheSize = cacheSize;
	this->multithreadTime = multithreadTime;
	this->cacheTime = cacheTime;
}

void PDFEngine::addPageDecorations(Page* pageObj, int pageNum, QImage renderedImg)
{
	//Add hyperlinks to page
	Poppler::Page* page = doc->page(pageNum - 1);
	addHyperlinksToPage(pageObj, page, renderedImg);
	//If there has been a selection from searching in the past, be sure to show it
	if (selectedRect.length() > 0 && selectedRect.at(0).x() != 0 && selectedRect.at(0).y() != 0 && selectedRect.at(0).width() != 0 && selectedRect.at(0).height() != 0 && pageNum == foundPageNum) {
		QList<QRectF> pageRects;
		for (int i = 0; i < selectedRect.length(); i++)
			pageRects.append(QRectF(selectedRect.at(i).x() * scaleValue / 75, selectedRect.at(i).y() * scaleValue / 75, selectedRect.at(i).width() * scaleValue / 75, selectedRect.at(i).height() * scaleValue / 75));
		pageObj->drawSelection(pageRects);
		foundPageNum = -1;
		selectedRect.clear();
	}
	delete page;
}

void PDFEngine::cancelFindAllWorker()
{
	//If the user closes the find all dialog or starts another search
	if (!currentFindAllWorker)
		return;

	disconnect(currentFindAllWorker, &FindAllWorker::finishedResult, this, &PDFEngine::findAllResult);
	disconnect(currentFindAllWorker, &FindAllWorker::finished, this, &PDFEngine::cancelFindAllWorker);

	currentFindAllWorker->blockSignals(true);

	currentFindAllWorker->cancel();
	currentFindAllThread->requestInterruption();

	currentFindAllThread->quit();
	currentFindAllThread->wait();

	delete currentFindAllWorker;
	currentFindAllThread->deleteLater();

	currentFindAllWorker = nullptr;
	currentFindAllThread = nullptr;
}

void PDFEngine::cancelFindAllWorkerGracefully()
{
	cancelFindAllWorker();
	emit findAllBoxMsg("Completed");
}

void PDFEngine::findAllResult(SearchResult result)
{
	if (!result.done) emit sendFindAllResult(result);
}

void PDFEngine::onPageRendered(int pageNum, QImage renderedImg, int elapsedTime, int scale, Poppler::Page::Rotation rotation)
{
	if (doc == NULL) return;

	if (scale != scaleValue || rotation != pdfRotation) {
		if (renderThreadList.contains(pageNum)) {
			PageRendererWorker* w = renderThreadList[pageNum].worker;
			if (w->getScale() != scaleValue || w->getRotation() != pdfRotation) {
				killThread(renderThreadList[pageNum]);
				renderThreadList.remove(pageNum);
			}
		}
		return;
	}
	
	//Update previous default page with newly rendered page, if it has been taking too long add it to cache
	for (int i = 0; i < previousPages.length(); i++) {
		if (previousPages.at(i)->getPageNumber() == pageNum) {
			if (elapsedTime > cacheTime && pageCache.maxCost() != cacheSize * 1024 * 1024)
					pageCache.setMaxCost(cacheSize * 1024 * 1024);
			if (pageCache.maxCost() == cacheSize * 1024 * 1024) {
				PageCacheObject* cacheObject = new PageCacheObject();
				cacheObject->image = QImage(renderedImg);
				cacheObject->pdfRotation = pdfRotation;
				cacheObject->scaleValue = scaleValue;
				pageCache.insert(pageNum, cacheObject, renderedImg.width() * renderedImg.height() * renderedImg.depth() / 8);
			}
			previousPages.at(i)->loadPixmap(&renderedImg);
			previousPages.at(i)->resize(renderedImg.width(), renderedImg.height());
			addPageDecorations(previousPages.at(i), pageNum, renderedImg);
			updateRenderTimeAvgs(elapsedTime);
			emit pageFinished();
			break;
		}
	}
	
	//Clean up thread and worker
	if (renderThreadList.contains(pageNum)) {
		killThread(renderThreadList[pageNum]);
		renderThreadList.remove(pageNum);
	}
}

void PDFEngine::goToPhrase(int page, QList<QRectF> rect)
{
	//Go to specific phrase the user selects regardless of whatever tab is open in the viewer
	setCurrentPage(page);
	selectedRect = rect;
	foundPageNum = page;

	emit attentionNeeded();
}

bool PDFEngine::setCurrentPageSignal(int page)
{
	//Set current page using normal function
	bool result = setCurrentPage(page);

	//If successful, clear all other pages of selections and notify viewer of page change
	if (result) {
		for (int i = 0; i < previousPages.length(); i++) {
			if (previousPages.at(i)->getPageNumber() != page) {
				previousPages.at(i)->drawSelection({ QRectF(0, 0, 0, 0) });
			}
		}
		emit pageChanged();
	}

	return result;
}

void PDFEngine::recursivelyFillModel(QVector<Poppler::OutlineItem> currentItem, QStandardItem* rootItem, NavigationBar* navBar)
{
	//Add all the children recursively to the model, in addition saving the page number in a tuple with the item pointer
	for (int i = 0; i < currentItem.size(); i++) {
		Poppler::OutlineItem newItem = currentItem.at(i);
		QStandardItem *newModelItem = new QStandardItem(newItem.name());
		newModelItem->setEditable(false);
		rootItem->appendRow(newModelItem);

		NavTuple nTuple;
		//Add either internal destination (page number) or external destination (web hyperlink)
		if (newItem.destination() && !newItem.destination().isNull()) {
			nTuple.pageNum = newItem.destination()->pageNumber();
			nTuple.url = "";
		}
		else if (newItem.uri() != "") {
			nTuple.pageNum = -1;
			nTuple.url = newItem.uri();
		}
		nTuple.sItem = newModelItem;
		navBar->navItems.push_back(nTuple);

		if (newItem.hasChildren())
			recursivelyFillModel(newItem.children(), newModelItem, navBar);
	}
}

void PDFEngine::updateRenderTimeAvgs(qint64 elapsed)
{
	//Keep track of elapsed time for 5 most recent successful runs, use multithreading if taking too long
	if (elapsed < 0) return;
	
	renderTimes.push_back(elapsed);

	if (renderTimes.size() > 5)
		renderTimes.removeFirst();

	qint64 avg = 0;
	for (qint64 sample : renderTimes)
		avg += sample;
	avg /= renderTimes.size();

	useMultithreading = avg > multithreadTime;
}

void PDFEngine::updateHeightValues(bool total)
{
	//Either calculate the total document height with spacing or get all the page heights
	for (int i = 0; i < getTotalNumberOfPages(); i++) {
		Poppler::Page* page = doc->page(i);
		QSizeF size = page->pageSizeF();
		QRectF pt(0.0, 0.0, size.width(), size.height());

		//If page is rotated 90 or 270, use width instead of height
		int h = int((((pdfRotation == Poppler::Page::Rotate0 || pdfRotation == Poppler::Page::Rotate180) ? pt.height() : pt.width()) / 72.0f) * (72.0f * scaleValue / 75.0f));

		if (total)
			documentHeight += h + 20;
		else
			allPageHeights.push_back(h);

		delete page;
	}
}

bool PDFEngine::documentSearch(Poppler::Page* page, int pageNum, std::string phrase, QList <QRectF>* foundRect, Poppler::Page::SearchDirection direction, Poppler::Page::Rotation rotation)
{
	//Index is saved throughout runs
	static int vectorIndex = -1;
	
	bool result = false;

	//Returns list of all results found for the page
	QList<Poppler::TextBox*> words = page->textList(pdfRotation);
	QList <SearchResult> results = FindAllWorker::wordBoxSearch(words, Poppler::Page::SearchDirection::NextResult, pageNum, QString::fromStdString(phrase), NULL, NULL, NULL, NULL, NULL, NULL);
	QList <QList<QRectF>> pageResults;
	for (int i = 0; i < results.length(); i++) pageResults.append(results.at(i).foundRect);

	//If we are on a new page or the index fell outside of the bounds reset it back to default
	if (pageNum != searchPos || vectorIndex < -1)
		vectorIndex = -1;

	//Increment index depending on direction
	vectorIndex += direction == Poppler::Page::PreviousResult ? -1 : 1;

	//Return the result at the current index
	if ((direction == Poppler::Page::PreviousResult && vectorIndex >= 0) || (direction == Poppler::Page::NextResult && vectorIndex < pageResults.length())) {
		result = true;
		*foundRect = pageResults.at(vectorIndex);
		searchPos = pageNum;
	}
	
	return result;
}

void PDFEngine::addHyperlinksToPage(Page* page, Poppler::Page* popplerPage, QImage image)
{
	QList<Poppler::Link*> links = popplerPage->links();

	//Add all necessary web hyperlink objects
	for (int i = 0; i < links.length(); i++) {
		if (links.at(i)->linkType() == Poppler::Link::Browse) {
			auto* lb = static_cast<Poppler::LinkBrowse*>(links.at(i));
			QRectF r = lb->linkArea().normalized();
			page->addHyperlink(new HyperlinkObject(page, toImageRect(QRectF(r.x() * popplerPage->pageSizeF().width(), r.y() * popplerPage->pageSizeF().height(), r.width() * popplerPage->pageSizeF().width(), r.height() * popplerPage->pageSizeF().height()),image,popplerPage), lb->url()));
		}
	}
	qDeleteAll(links);
	QList<Poppler::TextBox*> textBoxes = popplerPage->textList();
	QVector<bool> breakAfter(textBoxes.length(), true);
	for (int i = 0; i + 1 < textBoxes.length(); i++) {
		QRectF currentBox = textBoxes.at(i)->boundingBox(), nextBox = textBoxes.at(i + 1)->boundingBox();
		if (qAbs(nextBox.center().y() - currentBox.center().y()) < currentBox.height() * 0.5) breakAfter[i] = textBoxes.at(i)->hasSpaceAfter() || nextBox.left() - currentBox.right() > currentBox.height() * 0.3; //same line, different text box
		else breakAfter[i] = !(textBoxes.at(i)->text().trimmed().endsWith('-') && nextBox.top() >= currentBox.center().y() && nextBox.top() - currentBox.bottom() <= currentBox.height() * 1.2); //different line
	}
	for (int i = 0; i < textBoxes.length(); i++) {
		QString word = textBoxes.at(i)->text().trimmed();
		while (!word.isEmpty() && (word.front().unicode() >= 0x7F || QString("([{<\"'").contains(word.front())))	word.remove(0, 1);
		if ((word.startsWith("http://", Qt::CaseInsensitive) || word.startsWith("https://", Qt::CaseInsensitive) || word.startsWith("www.", Qt::CaseInsensitive))) {
			int lastIdx = i;
			//Add other possible text boxes
			for (int j = i + 1; j < textBoxes.length() && !breakAfter[lastIdx]; j++) {
				if (textBoxes.at(lastIdx)->hasSpaceAfter()) break;
				QString next = textBoxes.at(j)->text();
				QString nextTrim = next.trimmed();
				if (nextTrim.isEmpty() || next.contains(' ') || next.contains('\t')) break;
				if (nextTrim.startsWith("http", Qt::CaseInsensitive) ||	nextTrim.startsWith("www.", Qt::CaseInsensitive)) break;
				word += nextTrim;
				lastIdx = j;
			}
			//Remove possible illegal characters from end of url
			while (!word.isEmpty() && ((word.back().unicode() >= 0x7F && !word.back().isLetterOrNumber()) || QString(".,;:!?)]}>\"'").contains(word.back()))) word.chop(1);
			if (!word.startsWith("http", Qt::CaseInsensitive)) word.prepend("https://");
			if (QUrl::fromUserInput(word).host().contains('.') || QUrl::fromUserInput(word).host() == "localhost" || QUrl::fromUserInput(word).host().contains(":"))	for (int k = i; k <= lastIdx; k++)	page->addHyperlink(new HyperlinkObject(page, toImageRect(textBoxes.at(k)->boundingBox(), image, popplerPage), word, true));
			i = lastIdx;
		}
	}
	for (int i = 0; i < textBoxes.length(); i++) delete textBoxes.at(i);
}

void PDFEngine::killThread(PageRenderThread thread)
{
	//If multihreading run is cancelled
	thread.worker->cancel();
	disconnect(thread.worker, &PageRendererWorker::finished, this, &PDFEngine::onPageRendered);
	thread.renderThread->quit();
	thread.renderThread->wait();
}

void PDFEngine::unlockDocument()
{
	while (doc != NULL && doc->isLocked()) {
		PasswordBoxDialog* dialog = new PasswordBoxDialog();
		
		//If user rejects dialog, document will fail to load
		if (dialog->exec() == QDialog::Rejected) {
			failedToLoad();
			return;
		}

		//Attempt unlock, output error message if incorrect password was entered
		if (doc->unlock(dialog->getPassword().toLatin1(), dialog->getPassword().toLatin1()) != 0)
			QMessageBox::warning(NULL, "Incorrect Password", "Incorrect password!\nPlease try again.");
		else {
			password = dialog->getPassword();
			hasPassword = true;
		}

		delete dialog;
	}
}

void PDFEngine::failedToLoad(){	success = false;}

QRectF PDFEngine::toImageRect(QRectF r, QImage image, Poppler::Page* popplerPage)
{
	switch (pdfRotation) {
	default:
	case Poppler::Page::Rotate0:
		return QRectF(r.x() / popplerPage->pageSizeF().width() * image.width(), r.y() / popplerPage->pageSizeF().height() * image.height(),	r.width() / popplerPage->pageSizeF().width() * image.width(), r.height() / popplerPage->pageSizeF().height() * image.height());
	case Poppler::Page::Rotate90:
		return QRectF((1.0 - (r.y() + r.height()) / popplerPage->pageSizeF().height()) * image.width(), r.x() / popplerPage->pageSizeF().width() * image.height(), r.height() / popplerPage->pageSizeF().height() * image.width(), r.width() / popplerPage->pageSizeF().width() * image.height());
	case Poppler::Page::Rotate180:
		return QRectF((1.0 - (r.x() + r.width()) / popplerPage->pageSizeF().width()) * image.width(), (1.0 - (r.y() + r.height()) / popplerPage->pageSizeF().height()) * image.height(), r.width() / popplerPage->pageSizeF().width() * image.width(), r.height() / popplerPage->pageSizeF().height() * image.height());
	case Poppler::Page::Rotate270:
		return QRectF(r.y() / popplerPage->pageSizeF().height() * image.width(), (1.0 - (r.x() + r.width()) / popplerPage->pageSizeF().width()) * image.height(), r.height() / popplerPage->pageSizeF().height() * image.width(), r.width() / popplerPage->pageSizeF().width() * image.height());
	}
}

Poppler::Document* PDFEngine::check1()
{
	//Reload document if issues crop up
	if (checkFileAvailable(fileName) == "")	return NULL;
	delete doc;
	doc = Poppler::Document::load(QString::fromStdString(fileName));
	if (doc == NULL) return NULL;
	if (hasPassword) doc->unlock(password.toLatin1(), password.toLatin1());
	doc->setRenderHint(Poppler::Document::Antialiasing, true);
	doc->setRenderHint(Poppler::Document::TextAntialiasing, true);
	return doc;
}

Poppler::Document* PDFEngine::check1Static(void* ctx)
{
	auto* self = static_cast<PDFEngine*>(ctx);
	return self->check1();
}

std::string PDFEngine::checkFileAvailable(std::string fileName)
{
	//Check if file exists
	QString utf8Fn = QString::fromUtf8(fileName.c_str());
	QFileInfo checkFile(utf8Fn);

	if (!(checkFile.exists() && checkFile.isFile())) {
		//Loading was unsuccessful
		failedToLoad();

		//Display error msgbox
		QMessageBox msgBox(parentWindow);
		msgBox.setIcon(QMessageBox::Critical);
		msgBox.setWindowTitle(tr("File Not Found"));
		msgBox.setText(tr("The PDF file %1 could not be found.").arg(utf8Fn));
		msgBox.setInformativeText(tr("The file may have been moved, renamed, or deleted."));
		QPushButton* closeTabBtn = msgBox.addButton("Close tab", QMessageBox::RejectRole);
		QPushButton* locateFileBtn = msgBox.addButton("Locate file...", QMessageBox::AcceptRole);
		
		//Reload the file if accepted or get the viewer to close the tab
		Viewer* vwr = reinterpret_cast<Viewer*>(parentWindow);

		if (msgBox.exec() == QMessageBox::Accepted)	vwr->reloadFile();
		else vwr->reloadFile(false);
	
		return {};
	}
	else
		return fileName;
}

bool PDFEngine::reloadDocAndPage()
{
	//Reload the current page
	if (checkFileAvailable(fileName) == "")	return false;
	delete doc;
	doc = Poppler::Document::load(QString::fromStdString(this->fileName));
	if (doc == NULL) return false;
	if (hasPassword) doc->unlock(password.toLatin1(), password.toLatin1());
	doc->setRenderHint(Poppler::Document::Antialiasing, true);
	doc->setRenderHint(Poppler::Document::TextAntialiasing, true);
	Poppler::Page* page = doc->page(currentPage - 1);
	bool result = page != NULL;
	delete page;
	return result;
}